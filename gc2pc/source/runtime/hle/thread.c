#include <math.h>
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
/* Cooperative guest threads: one host thread per guest thread, a baton decides who runs.
 * Matches how the game uses OSThread (explicit OSYieldThread polling loops). */
#include "hle.h"
#ifdef _WIN32
#include <windows.h>
typedef CRITICAL_SECTION os_mutex; typedef CONDITION_VARIABLE os_cond; typedef HANDLE os_thread;
#define os_mutex_init(m) InitializeCriticalSection(m)
#define os_mutex_lock(m) EnterCriticalSection(m)
#define os_mutex_unlock(m) LeaveCriticalSection(m)
#define os_cond_wait(cv, m) SleepConditionVariableCS(cv, m, INFINITE)
#define os_cond_broadcast(cv) WakeAllConditionVariable(cv)
typedef DWORD (WINAPI *os_thread_fn)(LPVOID);
#define OS_THREAD_RET DWORD WINAPI
static int os_thread_start(os_thread* t, os_thread_fn fn, void* arg) {
    *t = CreateThread(NULL, 16u << 20, fn, arg, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!*t) return -1; CloseHandle(*t); return 0;
}
#define os_thread_exit() ExitThread(0)
#define OS_THREAD_RETURN return 0
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>   /* T99z17: usleep */
typedef pthread_mutex_t os_mutex; typedef pthread_cond_t os_cond; typedef pthread_t os_thread;
#define os_mutex_init(m) pthread_mutex_init(m, NULL)
#define os_mutex_lock(m) pthread_mutex_lock(m)
#define os_mutex_unlock(m) pthread_mutex_unlock(m)
#define os_cond_wait(cv, m) pthread_cond_wait(cv, m)
#define os_cond_broadcast(cv) pthread_cond_broadcast(cv)
typedef void* (*os_thread_fn)(void*);
#define OS_THREAD_RET void*
static int os_thread_start(os_thread* t, os_thread_fn fn, void* arg) {
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 16u << 20);
    int r = pthread_create(t, &a, fn, arg); pthread_attr_destroy(&a); if (!r) pthread_detach(*t); return r;
}
#define os_thread_exit() pthread_exit(NULL)
#define OS_THREAD_RETURN return NULL
#endif

void hle_OSYieldThread(Ctx* c);
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
typedef struct GThread {
    u32 gaddr, entry, arg, stack_top; int state;  /* 0 free 1 suspended 2 ready 3 dead */
    Ctx ctx; os_thread th; int has_host; u32 ie; int suspend; u32 sleep_q;   /* state 4 = sleeping on sleep_q */
    int prio;   /* 0 = highest .. 31 = lowest, as OSCreateThread / OSSetThreadPriority set it */
    int prio_seen;   /* T80: last base priority read from game memory + 1 (0 = none yet): each change is logged once */
    int irq;    /* its interrupt-callback depth while it is switched out */
    unsigned long long run_since;   /* real time it last got the CPU */
    int forced, pend_resume;   /* forced: handed the CPU to a lower-priority thread by hle_preempt (see OSResumeThread) */
    int gone;   /* its host thread has really ended (a thread cancelled while switched out keeps a parked host thread) */
    int kill;   /* T99z17 program switch: its program has ended; its host thread ends as soon as it wakes */
    int guest_sleep;   /* sleeping in OSSleepThread on a guest queue (only OSWakeupThread wakes it on the console) */
    unsigned long long starve_since;   /* hle_starve_check: real time it was first seen ready but not running (0 = not) */
    unsigned long long wake_at;        /* hle_busy_wait: time base value when its timed wait ends */
} GThread;
#define MAXT 64
static GThread g_t[MAXT]; static int g_nt = 0, g_cur = 0, g_inited = 0;
static u32 g_wait_ep[MAXT];   /* counts the times each thread waited (yield, sleep, hand-over): see hle_queue_dvd_done */
static os_mutex g_m;
#ifdef _WIN32
static os_cond g_cv = CONDITION_VARIABLE_INIT;
#else
static os_cond g_cv = PTHREAD_COND_INITIALIZER;
#endif
static int g_baton = 0;
static int g_in_irq;   /* inside an "interrupt" callback: rescheduling waits until it returns, as on the console */
/* the SDK keeps the running thread at 0x800000E4 (OS_CURRENT_THREAD); game copies of OSGetCurrentThread read it */
#define CUR_CHANGED(i) ST32(0x800000E4, g_t[(i)].gaddr)

static void tinit(Ctx* c) {
    if (g_inited) return; g_inited = 1; os_mutex_init(&g_m);
    g_t[0].gaddr = 0x80000800; g_t[0].ie = 1; g_t[0].state = 2; g_t[0].ctx = *c; g_t[0].prio = 16; g_nt = 1;
    g_t[0].has_host = 1;   /* the main thread runs on the program's own thread: resuming it after it suspended itself (SpongeBob: The Movie sleeps
                            * with an alarm + OSSuspendThread) must not start a second host thread for it at entry 0 */
    ST16(0x80000800u + 0x2c8, 2); ST32(0x80000800u + 0x2cc, 0); ST32(0x80000800u + 0x2d0, 16); ST32(0x80000800u + 0x2d4, 16);   /* the main thread's OSThread: running (see prio_sync) */ g_cur = 0; g_baton = 0; CUR_CHANGED(0);
}
/* gc2pc_threadboot: OSInit must publish the main thread at 0x800000E4 (OS_CURRENT_THREAD) before any thread call: Spyro's own
 * OSGetCurrentThread copy runs first and paints the main stack with 0x12345678 (zero bounds painted all of RAM). */
void hle_thread_boot(Ctx* c) { tinit(c); }
int hle_main_ready(void) { return g_inited && g_t[0].state == 2 && g_cur != 0; }   /* gc2pc_retraceholdmain: the main thread is ready but another thread has the CPU */
u32 hle_int_get(void); void hle_int_set(u32 v); void hle_vi_main_turn(void); void hle_present_ctx(Ctx* c);
u64 rt_tb_real_now(void);
/* GC2PC_PROF=1 (diagnostics): CPU time per guest thread, printed every ~2 s with the time spent sleeping for retraces */
static u64 g_prof_ns[64]; static int g_prof_on = -1; extern volatile unsigned long long g_prof_sleep_ns;
void hle_dump_guest_threads(FILE*);
void hle_prof_report(Ctx* c) {
    if (g_prof_on < 0) { const char* e = getenv("GC2PC_PROF"); g_prof_on = e ? (e[0] == '2' ? 2 : 1) : 0; }
    if (!g_prof_on) return;
    static u64 last; u64 now = rt_tb_real_now(); if (!last) { last = now; return; } if (now - last < 81000000ull) return;
    double tot = (double)(now - last) / 40.5e3; last = now;
    fprintf(stderr, "[prof] %.0f ms: retrace sleep %.0f ms |", tot, (double)g_prof_sleep_ns / 1e6); g_prof_sleep_ns = 0;
    for (int i = 0; i < g_nt && i < 64; i++) if (g_prof_ns[i]) { fprintf(stderr, " t%d(%08x)=%.0f", i, g_t[i].gaddr ? LD32(g_t[i].gaddr + 0x198) : 0, (double)g_prof_ns[i] / 40.5e3); g_prof_ns[i] = 0; }
    fprintf(stderr, "\n");
    if (g_prof_on == 2 && c) { g_t[g_cur].ctx = *c; hle_dump_guest_threads(stderr); }   /* GC2PC_PROF=2: where every thread is */
}
/* (T99z14 gc2pc_lrjump: a coroutine or fiber context copied from another one starts with no calls in progress: ctx->rsn = 0) */
/* gc2pc_switchcb: the SDK scheduler calls the callback set with OSSetSwitchThreadCallback(old, new) at every context switch.
 * JSystem (JKRThread) uses it to give each thread its own current heap; without it Wind Waker's DVD thread left the global
 * current heap NULL for the main thread and the first "new" panicked.  The callback runs on the giving thread, before the
 * baton moves (as on the console, where it runs inside the scheduler).  GC2PC_NO_SWITCHCB=1 turns it off. */
typedef struct { u32 a; const char* n; } FNmT;
#define g_fname_table PROGSW_TABLE(FNmT, fname_table)
static u32 g_swcb, g_swcb_def; static int g_swcb_busy;
/* T99z26 gc2pc_swcbatomic (Wind Waker: OSPanic in mDoExt_setCurrentHeap at the title screen, the "crash at the start of the main
 * menu", Test 153; reproduced in the test rig, gone with this change).  The switch callback is guest code run on the giving thread's context, and a
 * loop back-edge inside it (JKRThreadSwitch walks its thread list) could be taken as a long loop and preempted: another thread got
 * the CPU in the middle of the report, after the old thread's heap had been saved and before the new one's was loaded, and ran
 * with whatever heap was current (0: the title screen's draw panicked).  On the console the callback runs inside the scheduler and
 * nothing switches threads there.  Now no thread switch is made while the callback runs.  GC2PC_NO_SWCBATOMIC=1: as before. */
static int g_sched_off;
static void swcb_invoke(Ctx* c, u32 a, u32 b) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SWCBATOMIC") != NULL;
    Ctx save = *c; c->r[3] = a; c->r[4] = b;
    if (!off) g_sched_off++;
    rt_call(c, g_swcb);
    if (!off && g_sched_off > 0) g_sched_off--;
    u32 r1 = save.r[1]; *c = save; c->r[1] = r1;
}
static int g_present_turn = -1;   /* T84: the thread that lent the CPU to the main thread for a present only (hle_run_main_now) */
static int g_lend_dirty;            /* T99z14 gc2pc_lendcb: a reported switch happened while the CPU was lent for a present */
static void swcb_call(Ctx* c, int from, int to) {
    if (!g_swcb || g_swcb_busy || from == to) return;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SWITCHCB") != NULL; if (off) return;
    if (g_swcb == g_swcb_def) return;   /* the SDK's own empty default */
    if (!rt_is_func(g_swcb)) return;
    /* T99z7 gc2pc_swcbsplit: the switch is reported in the two halves the SDK uses when a thread blocks and the CPU goes idle before
     * the next one runs: (old thread, NULL), then (NULL, new thread).  Every switch-callback user has to handle that sequence.  Wind
     * Waker's JKRThreadSwitch::callback (802b40ec) walks its thread list once, saving the current heap into the old thread's record and
     * loading the new thread's record, in list order.  Its ARAM / decompressor threads (priority 6-8) are listed before the main
     * thread and run first before the callback is installed, so their records hold 0.  A direct (main, ARAM thread) call therefore
     * loaded 0 first and then saved that 0 as the main thread's heap.  The main thread came back with no current heap, and the next
     * resource load panicked in mDoExt_restoreCurrentHeap ("mDoExt_SaveCurrentHeap != 0", frame 61).  Here the main thread was
     * preempted that way at a disc-status poll every frame; on the console such a preemption mostly comes while it waits.
     * GC2PC_NO_SWCBSPLIT=1: one call (old, new), as before. */
    static int split = -1; if (split < 0) split = getenv("GC2PC_NO_SWCBSPLIT") == NULL;
    g_swcb_busy = 1;
    if (g_present_turn >= 0) g_lend_dirty = 1;   /* T99z14 gc2pc_lendcb */
    if (split) {
        static unsigned n; if (!n++) fprintf(stderr, "[os] T99z7: thread switches are reported to the game's switch callback (%08x) as (old, none) then (none, new), as when the CPU goes idle in between\n", g_swcb);
        swcb_invoke(c, g_t[from].gaddr, 0);
        swcb_invoke(c, 0, g_t[to].gaddr);
    } else swcb_invoke(c, g_t[from].gaddr, g_t[to].gaddr);
    g_swcb_busy = 0;
}
static int g_quiet_switch;          /* T84: such a turn is not a thread switch for the game (no switch-thread callback) */
extern int g_spin_polling;   /* os.c: set while a thread's status-call spin polls (hle_spin_poll) */
static int lendcb_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_LENDCB") == NULL; return on; }
static void switch_to(int to, Ctx* c) {   /* hand the baton over and wait until it returns */
    /* T85: g_spin_polling belongs to the thread that set it.  It stayed set across the switch made from inside that very poll, so the
     * thread that received the CPU ran with it on: every loop back-edge of ITS code then counted as "a status-call spin", where an
     * equal-priority thread may take the CPU at once.  Paper Mario TTYD's main thread was taken off the CPU in the middle of its display
     * sort (qqsort keeps its work arrays and comparator in fixed globals) by the disc-manager thread, which sorts with the same
     * function and wrote its own comparator into them: the sort never ended.  The log showed no switch note because the note is
     * skipped for spins.  Now the flag is cleared when a thread leaves the CPU and put back when it returns. */
    const int spin_saved = g_spin_polling; g_spin_polling = 0;
    int me = g_cur; g_wait_ep[me]++;
    { extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); static int bt = -1; static unsigned k; if (bt < 0) bt = getenv("GC2PC_SWITCHBT") != NULL;   /* diagnostics: where a thread other than the main one is switched out */
      if (bt && me != 0 && (k++ % 150) == 0 && k < 3000) { fprintf(stderr, "[switchbt] thread %d -> %d (state %d), lr %08x, guest stack:\n", me, to, g_t[me].state, c->lr); rt_guest_backtrace(stderr, c, "    "); } }
    if (!g_quiet_switch) swcb_call(c, me, to);
    if (g_prof_on > 0 && me < 64 && g_t[me].run_since) g_prof_ns[me] += rt_tb_real_now() - g_t[me].run_since; g_t[me].ctx = *c; g_t[me].ie = hle_int_get(); hle_int_set(g_t[to].ie); g_t[me].irq = g_in_irq; g_in_irq = g_t[to].irq;
    os_mutex_lock(&g_m); g_baton = to; g_cur = to; CUR_CHANGED(to); os_cond_broadcast(&g_cv);
    if (g_t[me].state == 3) { os_mutex_unlock(&g_m); return; }
    while (g_baton != me && !g_t[me].kill) os_cond_wait(&g_cv, &g_m);
    if (g_t[me].kill) { g_t[me].gone = 1; os_cond_broadcast(&g_cv); os_mutex_unlock(&g_m); os_thread_exit(); }   /* T99z17 */
    os_mutex_unlock(&g_m); g_cur = me; CUR_CHANGED(me); *c = g_t[me].ctx; hle_int_set(g_t[me].ie); g_in_irq = g_t[me].irq; g_t[me].run_since = rt_tb_real_now(); g_spin_polling = spin_saved;
    if (me == 0) { extern void rt_prog_main_turn(void); rt_prog_main_turn(); }   /* T99z17: a program switch asked for by another thread */
    /* T99z19 gc2pc_lendquiet (Wind Waker: OSPanic in mDoExt_setCurrentHeap at the opening scene, frame ~13000).  The lender sets
     * g_quiet_switch before it hands the CPU to the main thread for a present, so that hand-over is no switch for the game.  The flag
     * stayed set during the whole present turn: a thread the retrace callbacks woke there (Wind Waker's JASTaskThread, priority 3) was
     * switched in and out with no report to the game's switch callback, its heap changes stayed in force, and g_lend_dirty was never
     * set, so the lender came back without its heap (T99z14 lendcb never fired).  The turn itself now reports its switches as usual;
     * only the hand-over and the hand-back stay quiet.  GC2PC_NO_LENDQUIET=1: as before. */
    if (me == 0 && g_present_turn >= 0) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_LENDQUIET") != NULL; if (!off) g_quiet_switch = 0; }
    if (me == 0) { hle_present_ctx(c); hle_vi_main_turn(); hle_present_ctx(NULL); }   /* T96: see gc2pc_render_wait_hook */
    /* T84: a turn lent only for the present goes straight back to the lender; the main thread then carries on waiting (or with its
     * work) exactly where it was, and runs no game code in between */
    if (me == 0 && g_present_turn >= 0) {
        const int back = g_present_turn; g_present_turn = -1;
        /* T99z14 gc2pc_lendcb: the lender left without a switch report (T84: a present-only turn is no switch for the game).  When
         * other threads were switched in meanwhile (with reports), the game's switch callback may have changed per-thread state the
         * lender relies on: Wind Waker's JKRThreadSwitch loads each thread's own current heap, so the lender (its main thread) came
         * back with the heap of whichever thread ran last - an ARAM thread's 0 - and the title screen's draw panicked in
         * mDoExt_setCurrentHeap (frame ~781-901).  The lender's state was saved when it lent the CPU (hle_run_main_now); here it is
         * loaded again, as the console's callback does when a thread is switched back in.  GC2PC_NO_LENDCB=1: off. */
        if (g_lend_dirty && back != 0 && back < g_nt && g_t[back].state != 3 && lendcb_on() && g_swcb && g_swcb != g_swcb_def && rt_is_func(g_swcb) && !g_swcb_busy) {
            static unsigned n; if (n++ < 4) fprintf(stderr, "[os] T99z14: thread %d lent the CPU for a present and other threads ran meanwhile: the game's switch callback loads its state again\n", back);
            g_swcb_busy = 1; swcb_invoke(c, 0, g_t[back].gaddr); g_swcb_busy = 0;
        }
        g_lend_dirty = 0;
        if (back != 0 && back < g_nt && g_t[back].state != 3) { g_quiet_switch = 1; switch_to(back, c); g_quiet_switch = 0; }
    }
}
/* Scheduling.  The Dolphin OS always runs the highest-priority ready thread: a thread only gets the CPU from a
 * higher-priority one when that one waits (message, semaphore, retrace...), and a thread made ready with a higher
 * priority than the running one takes over at once.  Games depend on it (Mario Kart creates its loader thread before
 * setting up the heap that thread uses).  Waits are real sleeps; a sleeper also re-checks whenever nothing else can
 * run, so a wake-up the game delivers another way (its own copy of an SDK routine) is never lost.
 * Paper Mario keeps its original round-robin scheduler (games/G8ME01: LEGACY_SCHEDULER). */
#define PRIO_SCHED (!g_legacy_sched)
/* The game's own (translated) OSSetThreadPriority / mutex priority inheritance only update the OSThread structure
 * (base priority at +0x2d4, effective priority +0x2d0), so the scheduler takes each thread's priority from there
 * (Dragon Ball Z raises its main thread above a busy-waiting worker that way; with the creation priority kept, the
 * worker starved the main thread).  The base priority is used: the SDK only updates the effective one for a thread
 * that is not suspended, and priority inheritance through mutexes is not modelled. */
static void prio_sync(void) {
    for (int i = 0; i < g_nt; i++) {
        /* not the main thread's stand-in record at 0x80000800: that is the console's exception-vector area, which games
         * overwrite (Pokemon XD zeroed it), and its priority then read as 0.  The main thread outranked its equal-priority
         * sound loader, which never ran: minutes of loading between logos (r49).  Its priority changes come through
         * OSSetThreadPriority, which updates the host's copy directly. */
        static int lowsync = -1; if (lowsync < 0) lowsync = getenv("GC2PC_PRIO_LOWSYNC") != NULL;   /* diagnostics: the old behaviour */
        u32 g = g_t[i].gaddr; if (g < (lowsync ? 0x80000800u : 0x80003000u) || g >= GUEST_RAM_END - 0x300u || g_t[i].state == 3) continue;
        u32 p = LD32(g + 0x2d4); if (p >= 32 || (int)p == g_t[i].prio) continue;
        /* T80: a changed base priority is taken only when the structure still reads like one the SDK just updated: a live
         * state (ready 1 / running 2 / waiting 4) and an effective priority (+0x2d0) no lower than the new base (the SDK's
         * OSSetThreadPriority stores the base, then the effective one from it).  On the console the scheduler works from
         * its run queues, so memory that merely gets overwritten (Paper Mario TTYD: both of its busy-yielding worker threads
         * read back as priority 0 soon after they were created at 16, outranked the main thread and the game never drew a
         * frame) changes nothing there; here it re-ranked the threads.  The first changes are logged either way. */
        u32 st = LD16(g + 0x2c8), eff = LD32(g + 0x2d0);
        int ok = (st == 1 || st == 2 || st == 4) && eff <= p;
        { static int nolog = -1; static unsigned n; if (nolog < 0) nolog = getenv("GC2PC_NO_PRIOGUARD") != NULL;
          if (nolog) ok = 1;
          if (n < 6 && !(g_t[i].prio_seen == (int)p + 1)) { n++; g_t[i].prio_seen = (int)p + 1;
            fprintf(stderr, "[sched] thread %d (OSThread %08x): base priority in game memory changed %d -> %u (state %u, effective %u, words +2c8: %08x %08x %08x %08x %08x %08x; +0: %08x %08x; running thread %d) - %s\n",
                    i, g, g_t[i].prio, p, st, eff, LD32(g + 0x2c8), LD32(g + 0x2cc), LD32(g + 0x2d0), LD32(g + 0x2d4), LD32(g + 0x2d8), LD32(g + 0x2dc), LD32(g), LD32(g + 4), g_cur,
                    ok ? "taken" : "ignored: the structure was overwritten, not updated by the SDK"); } }
        if (ok) g_t[i].prio = (int)p;
    }
}
/* T99z22 gc2pc_lendhold (Wind Waker: OSPanic in mDoExt_setCurrentHeap before the main menu, frame ~750).  A thread that lent the
 * CPU to the main thread for a present (T84 hle_run_main_now, g_present_turn) stays "ready" while it waits for the turn to end, so
 * the starvation rule and the other pickers chose it in the middle of the turn ("thread 1 ... was ready for over 2 frames without
 * running: giving it a turn", Wind Waker's game thread): it went on with its work while the main thread was still inside the
 * present, and the later hand-back then switched to it quietly from wherever it waited, with the heap the switch callback had
 * saved before the lend.  The draw ran with no current heap.  Now only the hand-back gives the lender the CPU again.
 * GC2PC_NO_LENDHOLD=1: as before. */
static int lend_held(int k) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_LENDHOLD") != NULL;
    if (off || k != g_present_turn || k == 0) return 0;
    static unsigned n; if (n++ < 3) fprintf(stderr, "[sched] T99z22: thread %d lent the CPU for a present: it gets it back only when the present is done\n", k);
    return 1;
}
static int best_ready(int excl) {   /* highest priority ready thread other than excl; equal priorities rotate */
    int best = -1; prio_sync();
    for (int i = 1; i <= g_nt; i++) {
        int k = (g_cur + i) % g_nt;
        if (k == excl || g_t[k].state != 2) continue;
        if (g_present_turn >= 0 && lend_held(k)) continue;   /* T99z22 */
        if (best < 0 || g_t[k].prio < g_t[best].prio) best = k;
    }
    return best;
}
static int next_ready(int from) {
    if (PRIO_SCHED) return best_ready(from);
    for (int i = 1; i <= g_nt; i++) { int k = (from + i) % g_nt; if (g_t[k].state == 2 && !(g_present_turn >= 0 && lend_held(k))) return k; }   /* T99z22 */
    return -1;
}
/* Nothing can run: the threads waiting on a host-side key (message queue, semaphore, retrace) re-check what they wait
 * for.  A thread in OSSleepThread is woken only by OSWakeupThread on the console, and games rely on that: Mario
 * Superstar Baseball's loading-screen thread takes over the GX thread every time it wakes, so a spurious wake while the
 * main thread was drawing stopped the game ("gOz_GXSetTexture was called in thread that is not current GX thread").
 * Those sleepers are woken only after half a second with nothing able to run (a hang the console would not have). */
static int wake_sleepers(int guest_too) {
    int n = 0;
    for (int i = 0; i < g_nt; i++) if (g_t[i].state == 4 && g_t[i].suspend == 0 && (guest_too || !g_t[i].guest_sleep)) { g_t[i].state = 2; g_t[i].sleep_q = 0; g_t[i].guest_sleep = 0; n++; }
    return n;
}
static void idle_pause(void) {
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}
/* OSDisableScheduler / OSEnableScheduler: while the count is above 0 the running thread keeps the CPU at the points
 * where the host would hand it to another thread that became ready (a wakeup, a priority change, a long loop); it still
 * gives it up when it cannot go on (it sleeps or suspends itself), as the host has no other way to wait. */
static int g_sched_off;
HLE(OSDisableScheduler) { RET((u32)g_sched_off); g_sched_off++; }
HLE(OSEnableScheduler) { RET((u32)g_sched_off); if (g_sched_off > 0) g_sched_off--; }
/* a thread with a higher priority than the running one became ready: it runs now */
/* gc2pc_starvegrace: a thread given a turn by the starvation rule (hle_starve_check) keeps the CPU for a short while
 * instead of being sent back at the first interrupt poll.  Without it the turn lasted microseconds: Pokemon XD's
 * main thread waits for the GPU by spinning and never sleeps, and its priority-31 job thread got under 1% of the CPU.
 * GC2PC_STARVE_GRACE_MS=n sets the length in milliseconds (0 = off). */
static unsigned long long g_grace_end; static int g_grace_thr = -1;
static unsigned grace_ms(void) { static int v = -1; if (v < 0) { const char* e = getenv("GC2PC_STARVE_GRACE_MS"); v = e ? atoi(e) : 0; } return (unsigned)v; }
void hle_sched(Ctx* c) {
    if (!PRIO_SCHED || !g_inited || g_in_irq || g_t[g_cur].state != 2 || g_sched_off > 0) return;
    if (g_cur == g_grace_thr && rt_tb_real_now() < g_grace_end) return;
    int b = best_ready(g_cur);
    if (b >= 0 && g_t[b].prio < g_t[g_cur].prio) switch_to(b, c);
}
/* Every guest thread's call stack (hang watchdog / crash reports).  Read without the lock: it is diagnostics only. */
Ctx* g_main_ctx;   /* the main thread runs on this context (set by main) */
void rt_guest_backtrace(FILE* f, const Ctx* c, const char* indent);
static void coro_dump(FILE* f);
void hle_dump_guest_threads(FILE* f) {
    if (!g_inited) { if (g_main_ctx) { fprintf(f, "  guest main thread:\n"); rt_guest_backtrace(f, g_main_ctx, "    "); } return; }
    static const char* st[] = {"free", "suspended", "ready", "dead", "sleeping"};
    for (int i = 0; i < g_nt; i++) {
        const Ctx* c = (i == 0 && g_main_ctx) ? g_main_ctx : &g_t[i].ctx;
        fprintf(f, "  guest thread %d (OSThread %08x, %s%s):\n", i, g_t[i].gaddr, g_t[i].state >= 0 && g_t[i].state <= 4 ? st[g_t[i].state] : "?", i == g_cur ? ", running" : "");
        if (g_t[i].state == 3) continue;
        rt_guest_backtrace(f, c, "    ");
    }
    coro_dump(f);
}
/* Keep the game's OSThread structure in step with the host scheduler where the SDK's own code reads it: OSIsThreadTerminated
 * and OSJoinThread are often not identified and run translated (Super Mario Sunshine waits for its setup thread with
 * OSIsThreadTerminated).  OSThread: state u16 +0x2c8 (1 ready, 2 running, 4 waiting, 8 moribund), suspend +0x2cc,
 * priority +0x2d0, base priority +0x2d4, val (exit value) +0x2d8. */
static void gsync_exit(int i, u32 val) {
    u32 g = g_t[i].gaddr;
    if (i == 0 || g < 0x80003000u || g >= GUEST_RAM_END - 0x300u) return;
    /* T86: a DETACHED thread (attr bit 0, +0x2ca) ends in state 0, not "moribund" (8): nobody joins it, the SDK takes it off its lists.
     * Games test for that: the SDK's OSCreateIdleFunction only starts its priority-31 idle thread when IdleThread.state is 0, and
     * Swingerz Golf does its file work on that thread - after the first job ended the structure said 8, the idle thread was never
     * started again and the main thread waited for the second job for ever ("can no longer get into the main menu").
     * GC2PC_NO_DETACH=1: 8 as before. */
    static int nod = -1; if (nod == -1) nod = getenv("GC2PC_NO_DETACH") != NULL;
    ST16(g + 0x2c8, (!nod && (LD16(g + 0x2ca) & 1)) ? 0 : 8); ST32(g + 0x2d8, val);
}
static OS_THREAD_RET thread_main(void* p) {
    int id = (int)(intptr_t)p; GThread* t = &g_t[id];
    os_mutex_lock(&g_m); while (g_baton != id && !t->kill) os_cond_wait(&g_cv, &g_m);
    if (t->kill) { t->gone = 1; os_cond_broadcast(&g_cv); os_mutex_unlock(&g_m); OS_THREAD_RETURN; }   /* T99z17 */
    os_mutex_unlock(&g_m);
    Ctx* c = &t->ctx; memset(c, 0, sizeof *c);
    c->r[1] = t->stack_top - 8; c->r[3] = t->arg; c->msr = 0x2000;
    c->r[13] = g_t[0].ctx.r[13]; c->r[2] = g_t[0].ctx.r[2];
    rt_call(c, t->entry);
    t->state = 3; gsync_exit(id, c->r[3]); t->gone = 1;
    int n = next_ready(id); if (n < 0) n = 0;
    swcb_call(c, id, n); os_mutex_lock(&g_m);
    g_baton = n; g_cur = n; CUR_CHANGED(n); os_cond_broadcast(&g_cv); os_mutex_unlock(&g_m);
    OS_THREAD_RETURN;
}
static int thr_trace(void) { static int t = -1; static unsigned n; if (t < 0) t = getenv("GC2PC_THREADTRACE") != NULL; return t && n++ < 20000; }
static int find(u32 g) { for (int i = 0; i < g_nt; i++) if (g_t[i].gaddr == g) return i; return -1; }
HLE(OSCreateThread) {  /* BOOL OSCreateThread(thread, func, arg, stack, size, prio, attr) */
    tinit(c);
    if (thr_trace()) fprintf(stderr, "[thread] create %08x entry %08x prio %u lr=%08x\n", ARG(0), ARG(1), ARG(5), c->lr);
    int slot = find(ARG(0));
    if (slot >= 0 && g_t[slot].state == 3 && !g_t[slot].gone && slot != 0) { g_t[slot].gaddr = 0; slot = -1; }   /* cancelled while parked: leave that slot alone */
    else if (slot >= 0 && g_t[slot].state != 3) slot = -1;   /* a structure whose thread has ended is reused */
    if (slot < 0 && g_nt >= MAXT) { RET(0); return; }
    GThread* t = &g_t[slot >= 0 ? slot : g_nt]; memset(t, 0, sizeof *t);
    t->gaddr = ARG(0); t->entry = ARG(1); t->arg = ARG(2); t->stack_top = ARG(3); t->state = 1; t->suspend = 1; t->ie = 1;
    t->prio = (int)(ARG(5) & 31);
    if (ARG(0) >= 0x80003000u && ARG(0) < GUEST_RAM_END - 0x300u) {   /* what the SDK's OSCreateThread leaves in the structure */
        ST16(ARG(0) + 0x2c8, 2); ST32(ARG(0) + 0x2cc, 1);   /* "running": the SDK priority code then only stores the value (no run-queue edits) */
        ST16(ARG(0) + 0x2ca, (u32)(c->r[9] & 1));   /* T86: attr (OS_THREAD_ATTR_DETACH), 7th argument: see gsync_exit */
        ST32(ARG(0) + 0x2d0, (u32)t->prio); ST32(ARG(0) + 0x2d4, (u32)t->prio); ST32(ARG(0) + 0x2d8, 0);
        /* T60: the SDK also records the stack (stackBase +0x304, stackEnd +0x308) and writes the guard word 0xDEADBABE at
         * the bottom of the stack.  Games check that word themselves: Resident Evil 4's task scheduler found it missing,
         * reported "Stack overflow in Thread 0" and stopped (OSPanic scheduler.cpp:217).  GC2PC_NO_STACKMAGIC=1 turns it off. */
        static int nomagic = -1; if (nomagic < 0) nomagic = getenv("GC2PC_NO_STACKMAGIC") != NULL;
        u32 top = ARG(3), sz = ARG(4), end = top - sz;
        if (!nomagic && sz && sz < 0x01000000u && top > sz && end >= 0x80003000u && end + 4 <= GUEST_RAM_END) {
            ST32(ARG(0) + 0x304, top); ST32(ARG(0) + 0x308, end); ST32(end, 0xDEADBABEu);
        }
    }
    if (slot < 0) g_nt++;
    RET(1);
}
/* OSIsThreadTerminated: a thread the host runs is terminated once it has finished; one it never saw, by its structure */
int hle_thread_terminated(u32 g) {
    int i = find(g); if (i >= 0) return g_t[i].state == 3;
    if (g < 0x80003000u || g >= GUEST_RAM_END - 0x300u) return 1;
    u32 st = LD16(g + 0x2c8); return st == 8 || st == 0;
}
/* A thread the host never saw created: the game's own (translated) OSCreateThread filled in the SDK's OSThread, because
 * that SDK version's OSCreateThread was not identified.  Adopt it from the structure: OSContext gpr[1] (+0x04),
 * gpr[3] (+0x0c), srr0 = entry (+0x198); suspend count (+0x2cc), priority (+0x2d0). */
static int adopt_into(u32 g, int slot) {
    if (g < 0x80000000u || g >= GUEST_RAM_END || (slot < 0 && g_nt >= MAXT)) return -1;
    u32 entry = LD32(g + 0x198), sp = LD32(g + 0x04), arg = LD32(g + 0x0c);
    if (!rt_is_func(entry) || sp < 0x80000000u || sp >= GUEST_RAM_END) return -1;
    int idx = slot >= 0 ? slot : g_nt;
    GThread* t = &g_t[idx]; memset(t, 0, sizeof *t);
    t->gaddr = g; t->entry = entry; t->arg = arg; t->stack_top = sp + 8; t->state = 1; t->ie = 1;
    s32 sus = (s32)LD32(g + 0x2cc); t->suspend = sus > 0 && sus < 16 ? sus : 1;
    u32 pr = LD32(g + 0x2d0); t->prio = pr < 32 ? (int)pr : 16;
    fprintf(stderr, "[thread] adopted OSThread %08x (entry %08x, stack %08x, priority %d) created by the game's own OSCreateThread%s\n", g, entry, sp, t->prio, slot >= 0 ? " (structure reused after its previous thread ended)" : "");
    if (slot >= 0) return slot;
    return g_nt++;
}
static int adopt(u32 g) { return adopt_into(g, -1); }
HLE(OSResumeThread) {
    tinit(c); int i = find(ARG(0));
    if (thr_trace()) fprintf(stderr, "[thread] resume %08x (slot %d, suspend %d, state %d) by %d irq %d lr=%08x\n", ARG(0), i, i >= 0 ? g_t[i].suspend : -9, i >= 0 ? g_t[i].state : -9, g_cur, g_in_irq, c->lr);
    /* An OSThread structure can be reused for a new thread once the previous one has ended (Super Mario Sunshine runs its
     * boot loader and then its logo loader in the same gSetupThread).  When the game's own OSCreateThread set it up
     * again (state ready, suspended), the host thread that ended must not stand in for the new one. */
    if (i >= 0 && g_t[i].state == 3 && ARG(0) >= 0x80003000u && ARG(0) < GUEST_RAM_END - 0x300u && LD16(ARG(0) + 0x2c8) == 1) {
        /* reuse the slot only when its host thread has really ended; one cancelled while switched out is still parked
         * there and must never run again (the movie player's decoder threads), so the new thread gets a fresh slot */
        if (g_t[i].gone) { int j = adopt_into(ARG(0), i); if (j >= 0) i = j; }
        else { g_t[i].gaddr = 0; i = adopt(ARG(0)); }
    }
    if (i < 0) i = adopt(ARG(0)); if (i < 0) { RET(0); return; }
    int prev = g_t[i].suspend;
    /* On the console a lower-priority thread cannot run while a higher-priority one is ready, so it can only resume a
     * worker that has already suspended itself.  Here hle_preempt lets it run when the worker spins too long; a resume
     * that arrives before the worker reaches its OSSuspendThread is kept and cancels that suspend, as the console's
     * order of events would have it (Mario Superstar Baseball: the loader threads stayed suspended, nothing loaded). */
    if (g_t[i].suspend == 0 && g_t[i].forced && i != g_cur) g_t[i].pend_resume = 1;
    if (g_t[i].suspend > 0) g_t[i].suspend--;
    if (g_t[i].suspend == 0 && g_t[i].state == 1) {
        g_t[i].state = 2;
        if (!g_t[i].has_host) { g_t[i].has_host = 1; os_thread_start(&g_t[i].th, thread_main, (void*)(intptr_t)i); }
    }
    RET(prev);
    hle_sched(c);
}
/* the current thread can't run (suspended / sleeping): run others (or the "interrupts") until it is made ready again */
/* T99z91 gc2pc_switchpoll (SpongeBob SquarePants: Lights, Camera, Pants!: each frame took 0.3-7 s after the boot logos, so the game
 * looked frozen).  Its main thread and its seven loader threads share one thread queue: each one wakes all the others and goes to
 * sleep again until the disc read it waits for has finished.  The threads were always ready to run, so the CPU was never idle and the
 * disc's completion interrupt was only delivered at a loop back-edge poll (every 16,384 loop turns), which came seldom between
 * all those thread switches.  On the console the interrupt comes as soon as the read is done.  Now, when a thread blocks and the
 * CPU goes to another thread, pending interrupts are delivered first if none were for 1 ms.  GC2PC_NO_SWITCHPOLL=1: as before. */
void hle_poll_events(Ctx* c);
static int switchpoll_due(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SWITCHPOLL") != NULL;
    if (off || g_in_irq || g_sched_off > 0) return 0;
    static u64 last; const u64 now = rt_tb_real_now();
    if (now - last < 40500u) return 0;
    last = now;
    { static int said; if (!said) { said = 1; fprintf(stderr, "[sched] T99z91: interrupts are delivered at thread switches too (gc2pc_switchpoll)\n"); } }
    return 1;
}
static void block_current(Ctx* c) {
    int me = g_cur; g_wait_ep[me]++;
    { extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); static int bt = -1; static unsigned k; if (bt < 0) bt = getenv("GC2PC_YIELDBT") != NULL;   /* diagnostics (GC2PC_YIELDBT=1): where a thread other than the main one goes to sleep */
      if (bt && me != 0 && k++ < 12) { fprintf(stderr, "[yieldbt] thread %d (priority %d) blocks: state %d queue %08x, lr %08x, guest stack:\n", me, g_t[me].prio, g_t[me].state, g_t[me].sleep_q, c->lr); rt_guest_backtrace(stderr, c, "    "); } }
    g_t[me].forced = 0; g_t[me].pend_resume = 0; u64 idle0 = 0;
    for (long spins = 0; g_t[me].state != 2; spins++) {
        int n = next_ready(me);
        if (n >= 0 && n != me && switchpoll_due()) {   /* T99z91 gc2pc_switchpoll (see switchpoll_due) */
            { extern int g_gbp_switchpoll; g_gbp_switchpoll = 1; hle_poll_events(c); g_gbp_switchpoll = 0; }   /* T99z100: not the Game Boy Player's streams (hle/gbplayer.c) */
            if (g_t[me].state == 2) break;
            n = next_ready(me);
        }
        if (n >= 0 && n != me) { switch_to(n, c); idle0 = 0; }
        else if (me != 0 && g_t[0].state != 3) switch_to(0, c);   /* idle: let the main thread (it owns the window) do the waiting */
        else {   /* idle: only an interrupt callback (alarm, retrace, DVD...) can wake us */
            { void hle_vgpu_idle(void); hle_vgpu_idle(); }   /* T99z6 gc2pc_vglag: every thread waits: the modelled GPU draws what was written (hle/extra.c) */
            { static int dbg = -1; static u64 lastp; if (dbg < 0) dbg = getenv("GC2PC_BLOCKDBG") != NULL;
              if (dbg && rt_tb_real_now() - lastp > 40500000u) { lastp = rt_tb_real_now(); fprintf(stderr, "[block] thread %d idle, n=%d off=%d irq=%d:", me, n, g_sched_off, g_in_irq);
                for (int k = 0; k < g_nt; k++) fprintf(stderr, " %d:s%d/p%d/sus%d/q%08x/g%d/w%llu", k, g_t[k].state, g_t[k].prio, g_t[k].suspend, g_t[k].sleep_q, g_t[k].guest_sleep, (unsigned long long)g_t[k].wake_at); fprintf(stderr, "\n"); } }
            hle_poll_events(c);
            if (PRIO_SCHED && g_t[me].state != 2 && next_ready(me) < 0) {
                static u64 last; u64 now = rt_tb_real_now();
                if (!idle0) idle0 = now;
                if (now - last > 162000u) { last = now; wake_sleepers(now - idle0 > 20250000u); }   /* every 4 ms the host-key sleepers re-check */
                else {   /* nothing can run before an interrupt: sleep (at most 1 ms, alarms and DVD/audio callbacks are polled) */
                    u64 ns = hle_vi_until_retrace_ns();
                    if (ns > 1000000u) ns = 1000000u;
                    if (ns > 50000u) platform_sleep_ns(ns); else idle_pause();
                }
            }
        }
    }
}
HLE(OSSuspendThread) {
    tinit(c); int i = find(ARG(0));
    if (thr_trace()) fprintf(stderr, "[thread] suspend %08x (slot %d, suspend %d, state %d) by %d irq %d lr=%08x\n", ARG(0), i, i >= 0 ? g_t[i].suspend : -9, i >= 0 ? g_t[i].state : -9, g_cur, g_in_irq, c->lr);
    if (i < 0) { RET(0); return; }
    if (i == g_cur) g_t[i].forced = 0;
    if (i == g_cur && g_t[i].pend_resume) { g_t[i].pend_resume = 0; RET(0); return; }   /* see OSResumeThread */
    int prev = g_t[i].suspend++;
    if (g_t[i].state == 2 || g_t[i].state == 4) { if (g_t[i].state == 2) g_t[i].state = 1; }
    RET(prev);
    if (i == g_cur && g_t[i].state == 1) { u32 r3 = c->r[3]; block_current(c); c->r[3] = r3; }
}
HLE(OSIsThreadSuspended) { tinit(c); int i = find(ARG(0)); RET(i >= 0 && g_t[i].suspend > 0); }
HLE(OSSleepThread) {   /* OSSleepThread(OSThreadQueue*) */
    tinit(c); int me = g_cur; g_t[me].state = 4; g_t[me].sleep_q = ARG(0); g_t[me].guest_sleep = 1;
    block_current(c); g_t[me].guest_sleep = 0;
}
HLE(OSWakeupThread) {
    tinit(c); u32 q = ARG(0);
    { static int tr = -1; if (tr < 0) tr = getenv("GC2PC_WAKETRACE") != NULL; if (tr) { fprintf(stderr, "[wake] q=%08x lr=%08x by thread %d (prio %d):", q, c->lr, g_cur, g_t[g_cur].prio);
        for (int i = 0; i < g_nt; i++) if (g_t[i].sleep_q == q || g_t[i].state != 4) fprintf(stderr, " t%d st%d sq%08x p%d s%d", i, g_t[i].state, g_t[i].sleep_q, g_t[i].prio, g_t[i].suspend); fprintf(stderr, "\n"); } }
    for (int i = 0; i < g_nt; i++) if (g_t[i].state == 4 && g_t[i].sleep_q == q) { g_t[i].sleep_q = 0; g_t[i].state = g_t[i].suspend > 0 ? 1 : 2; }
    hle_sched(c);
}
/* host-side waits (message queues, semaphores, retrace): sleep on a key until hle_wake_key / OSWakeupThread(key) */
void hle_wait_on(Ctx* c, u32 key) {
    tinit(c);
    if (!PRIO_SCHED) { hle_OSYieldThread(c); return; }
    int me = g_cur; g_t[me].state = 4; g_t[me].sleep_q = key;
    block_current(c);
}
void hle_wake_key(Ctx* c, u32 key) {
    if (!g_inited) return;
    for (int i = 0; i < g_nt; i++) if (g_t[i].state == 4 && g_t[i].sleep_q == key) { g_t[i].sleep_q = 0; g_t[i].state = g_t[i].suspend > 0 ? 1 : 2; }
    if (c) hle_sched(c);
}
HLE(OSExitThread) {
    tinit(c); int me = g_cur; g_t[me].state = 3; gsync_exit(me, ARG(0)); g_t[me].gone = 1;
    int n = next_ready(me); if (n < 0) n = 0; switch_to(n, c); os_thread_exit();
}
/* A synchronous memory-card call (CARDRead, CARDWrite, CARDMount...) waits for the card on the console, so every other
 * thread gets to run meanwhile.  The host card answers at once; without this pass a game whose card thread fills in what
 * the main thread needs (Kirby Air Ride: the card's sector size, found by a probe thread an alarm wakes) spun forever
 * reading 0 bytes, because the lower-priority card thread never ran. */
/* A synchronous CARDMount takes several frames on the console (it reads the card's ID, directory and FAT blocks), and the
 * calling thread sleeps that long: other threads and timer alarms run meanwhile.  Kirby Air Ride's once-per-frame card
 * alarm probes the slot and records the sector size, which its loader then reads the save with; mounting at once left
 * that size 0 and the loader read 0 bytes forever.  Only the blocking mount waits (the asynchronous calls, which games
 * poll themselves, answer as before), and never from an interrupt callback.  Waits until the console clock has moved
 * two frames, or 150 ms of real time, whichever comes first. */
static u64 tb_now(void);
void hle_card_mount_wait(Ctx* c) {
    tinit(c);
    if (g_in_irq) return;
    const int me = g_cur;
    const u64 t_end = tb_now() + 2u * 675000u, r_end = rt_tb_real_now() + 150u * 40500u;
    while (tb_now() < t_end && rt_tb_real_now() < r_end) {
        hle_poll_events(c);
        int n = next_ready(me);
        if (n >= 0 && n != me) switch_to(n, c);
        else platform_sleep_ns(1000000u);
    }
}
void hle_card_sync_wait(Ctx* c) {
    tinit(c); hle_poll_events(c);
    int me = g_cur, n = next_ready(me);
    if (n >= 0 && n != me) switch_to(n, c);
}
void hle_starve_check(Ctx* c);
static int irq_nopreempt(void);   /* T99z19, below */
extern volatile int g_gx_frame_open; extern volatile int g_gx_main_yielded;
HLE(OSYieldThread) {
    tinit(c); g_wait_ep[g_cur]++;
    { extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); static int bt = -1; static unsigned k, ytlr; if (bt < 0) { const char* e = getenv("GC2PC_YIELDBT"); bt = e != NULL; if (e) ytlr = (unsigned)strtoul(e, NULL, 16); }   /* diagnostics: where do the threads other than the main one yield? (GC2PC_YIELDBT=lr also reports the main thread's yields from that return address) */
      if (bt && (g_cur != 0 || (ytlr > 1 && c->lr == ytlr && g_t[0].state == 2)) && k++ < 12) { fprintf(stderr, "[yieldbt] thread %d (priority %d) yields, lr %08x, guest stack:\n", g_cur, g_t[g_cur].prio, c->lr); rt_guest_backtrace(stderr, c, "    "); } }
    { extern volatile unsigned g_rawwrites, g_rawwrites_at_block; static int dbg = -1; static unsigned k; static long ylo; extern volatile long g_heartbeat; if (dbg < 0) { const char* e = getenv("GC2PC_YIELDLOG"); dbg = e != NULL; ylo = e ? atol(e) : 0; }   /* GC2PC_YIELDLOG=<frame>: from that presented frame on */
      if (dbg && g_heartbeat >= ylo && g_cur == 0 && g_gx_frame_open && g_rawwrites - g_rawwrites_at_block > 0 && c->lr != 0x802ab168u && k++ < 400) fprintf(stderr, "[yieldlog] frame %ld main thread yields %u raw writes into a frame (raw %u), lr %08x\n", (long)g_heartbeat, g_rawwrites - g_rawwrites_at_block, g_rawwrites, c->lr); }
    if (g_cur == 0) g_gx_main_yielded = 1;   /* gc2pc_retraceholdmain: the main thread reached its end-of-frame wait */
    if (g_cur == 0) g_gx_frame_open = 0;   /* gc2pc_frameopen: the main thread yields only once its frame is written (see gx_wrap.cpp) */
    hle_poll_events(c);
    if (g_sched_off > 0) return;
    /* A thread that keeps yielding is waiting (for the GPU, the next retrace...).  On the console that wait takes real
     * time, which the lowest-priority threads use; here it is a spin.  Pokemon XD runs its loading jobs on a priority-31
     * thread while the main thread spins in OSYieldThread + GXGetGPStatus: the job thread never ran and each logo took
     * about a minute.  Same rule as at retrace waits: a thread ready for 2 frames without running gets a turn (r49). */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_YIELDSTARVE") != NULL; if (!off && g_t[g_cur].state == 2) hle_starve_check(c); }
    int n = next_ready(g_cur);
    if (PRIO_SCHED && n >= 0 && g_t[n].prio > g_t[g_cur].prio && g_t[g_cur].state == 2) return;   /* only to equal or higher priority */
    if (n >= 0 && n != g_cur) switch_to(n, c);
}
/* The SDK scheduler's internals: when a thread routine the tool did not name runs translated (The Simpsons: Hit & Run's
 * OSSetThreadPriority), it calls into these, and the SDK's SelectThread could spin in its idle loop waiting for its own
 * run queue, which the host scheduler never fills.  They do nothing here: the run queue they would pick from is empty,
 * so the translated SDK code never switched threads at these points, and games were tested that way.  Letting the
 * host scheduler switch here (r39) ran Digimon World 4's loader thread before its objects were built (NULL call at
 * frame 1).  The host scheduler switches at the host thread calls and interrupts as before; it reads the priorities
 * the translated code stores in the OSThread structures (prio_sync). */
HLE(SelectThread) { RET(0); }
HLE(__OSReschedule) { (void)c; }
HLE(OSSetThreadPriority) {   /* BOOL OSSetThreadPriority(OSThread*, prio) */
    tinit(c); int i = find(ARG(0)); if (i < 0 || ARG(1) > 31) { RET(0); return; }
    g_t[i].prio = (int)ARG(1); RET(1);
    if (g_t[i].gaddr >= 0x80000800u && g_t[i].gaddr < GUEST_RAM_END - 0x300u) { ST32(g_t[i].gaddr + 0x2d0, ARG(1)); ST32(g_t[i].gaddr + 0x2d4, ARG(1)); }
    if (i == g_cur) { int b = best_ready(g_cur); if (PRIO_SCHED && !g_sched_off && b >= 0 && g_t[b].prio < g_t[g_cur].prio) switch_to(b, c); }
    else hle_sched(c);
}
HLE(OSGetThreadPriority) {   /* a thread the host has not seen yet: the priority its OSThread structure holds */
    tinit(c); int i = find(ARG(0));
    if (i >= 0) { RET((u32)g_t[i].prio); return; }
    if (ARG(0) >= 0x80003000u && ARG(0) < GUEST_RAM_END - 0x300u) { u32 p = LD32(ARG(0) + 0x2d0); RET(p <= 31 ? p : 16u); return; }
    RET(16u);
}
int hle_thread_index(void) { return g_cur; }
/* gc2pc_rawpresent: the context the running guest thread executes on (runtime/hw.c has none to hand) */
Ctx* hle_cur_ctx(void) { if (!g_inited || g_cur == 0) return g_main_ctx; return &g_t[g_cur].ctx; }
/* give the main thread one turn (it presents queued frames in switch_to), then continue */
void hle_run_main_now(Ctx* c) {
    if (g_inited && !g_sched_off && g_cur != 0 && g_t[0].state != 3 && g_t[g_cur].state == 2) {
        /* T84: the main thread only presents and hands the CPU straight back (switch_to, g_present_turn).  Before, it ran on from
         * wherever it had stopped - often a wait that had meanwhile ended - while this thread stayed stopped in the middle of its
         * work.  On the console the main thread would not have run until this thread waited.  Paper Mario TTYD's disc thread was
         * stopped inside qqsort (whose work arrays are fixed globals), the main thread ran its display sort with the same routine,
         * and one of the two sorts never ended (freeze at the intro / during dialogue).  GC2PC_EQUAL_PREEMPT=1: the old hand-over. */
        static int old = -1; if (old < 0) old = getenv("GC2PC_EQUAL_PREEMPT") != NULL;
        if (!old) {
            /* T99z14 gc2pc_lendcb: the save half of a switch report (lender, none) - it only records the lender's state, as when a
             * thread blocks - so the lender's state can be loaded again if other threads run before it gets the CPU back */
            if (lendcb_on() && g_swcb && g_swcb != g_swcb_def && rt_is_func(g_swcb) && !g_swcb_busy && g_cur > 0) {
                g_swcb_busy = 1; swcb_invoke(c, g_t[g_cur].gaddr, 0); g_swcb_busy = 0;
            }
            g_lend_dirty = 0; g_quiet_switch = 1; g_present_turn = g_cur; switch_to(0, c); g_quiet_switch = 0; return;
        }
        switch_to(0, c);
    }
}
/* Lower-priority threads get the CPU only while every higher-priority thread waits.  On the console the main thread waits
 * at the end of each frame (it finishes its work in well under 16 ms), so a low-priority loader thread always gets
 * time.  Here the main thread's frame also contains the host's own rendering and presenting, and when that takes the
 * whole frame its wait for the next frame never blocks - a ready lower-priority thread then starved for good.  Luigi's
 * Mansion's job thread (priority 17, below the main thread's 16) never ran the title screen's load job, so the title
 * waited for it forever and "Press Start" did nothing.  So at the main thread's per-frame wait points, a thread that
 * has been ready for more than two frames without running gets a turn (it gives the CPU back at its next wait). */
int hle_in_irq(void) { return g_in_irq; }
/* gc2pc_cdwaitrun (vi_dvd_pad.c hle_vi_copydisp_done): another thread, of any priority, is ready to run while the running
 * thread waits for the retrace after its display copy */
int hle_other_ready(void) {
    if (!g_inited || !PRIO_SCHED || g_in_irq || g_sched_off > 0 || g_t[g_cur].state != 2) return 0;
    int n = next_ready(g_cur); return n >= 0 && n != g_cur;
}
void hle_starve_check(Ctx* c) {
    if (!g_inited || !PRIO_SCHED || g_sched_off > 0) return;
    if (g_in_irq && irq_nopreempt()) return;   /* T99z19 gc2pc_irqnopreempt */
    u64 now = rt_tb_real_now(); int pick = -1;
    for (int k = 0; k < g_nt; k++) {
        if (k == g_cur || g_t[k].state != 2 || (g_present_turn >= 0 && lend_held(k))) { g_t[k].starve_since = 0; continue; }   /* T99z22 */
        if (!g_t[k].starve_since) { g_t[k].starve_since = now; continue; }
        if (now - g_t[k].starve_since > 1350000u && (pick < 0 || g_t[k].prio < g_t[pick].prio)) pick = k;   /* 33 ms of time base */
    }
    if (pick < 0) return;
    { static unsigned n; if (n++ < 8) fprintf(stderr, "[sched] thread %d (priority %d) was ready for over 2 frames without running: giving it a turn\n", pick, g_t[pick].prio); if (n <= 2) { fprintf(stderr, "[sched] threads:"); for (int k = 0; k < g_nt; k++) fprintf(stderr, " %d:state%d/prio%d%s", k, g_t[k].state, g_t[k].prio, k == g_cur ? "(running)" : ""); fprintf(stderr, "\n"); } }
    g_t[pick].starve_since = 0; g_t[g_cur].forced = 1;
    if (grace_ms()) { g_grace_thr = pick; g_grace_end = rt_tb_real_now() + (unsigned long long)grace_ms() * 40500u; }
    { static int lg = -1; static u64 acc, last_p; static unsigned turns; if (lg < 0) lg = getenv("GC2PC_SCHEDLOG") != NULL;
      if (lg) { u64 t0 = rt_tb_real_now(); switch_to(pick, c); u64 t1 = rt_tb_real_now(); acc += t1 - t0; turns++;
                if (t1 - last_p > 81000000u) { fprintf(stderr, "[schedlog] %u starve turns, thread %d held the CPU %.1f ms in total over the last %.1f s\n", turns, pick, (double)acc / 40500.0, (double)(t1 - last_p) / 40500000.0); acc = 0; turns = 0; last_p = t1; }
                return; } }
    switch_to(pick, c);
}
/* T83: how long the running thread has gone without waiting.  run_since only moves when a thread is switched back in; a thread
 * that waits without a switch (nothing else was ready, or a host-side sleep) kept an old run_since and counted as "running for
 * a long time" at once, so the 30 ms rules below fired in the middle of ordinary work. */
static u64 busy_ticks(void) {
    static u32 ep[MAXT]; static u64 since[MAXT]; u64 now = rt_tb_real_now(); int i = g_cur;
    if (ep[i] != g_wait_ep[i] || !since[i]) { ep[i] = g_wait_ep[i]; since[i] = now; }
    if (g_t[i].run_since > since[i]) since[i] = g_t[i].run_since;
    return now - since[i];
}
/* T83 (diagnostics): the first involuntary switches, with where the switched-out thread was */
static void preempt_note(Ctx* c, int to, const char* why) {
    extern void rt_guest_backtrace(FILE*, const Ctx*, const char*); static unsigned n; if (n >= 6) return; n++;
    fprintf(stderr, "[sched] thread %d (priority %d) switched out in the middle of its work for thread %d (priority %d): %s, lr %08x\n", g_cur, g_t[g_cur].prio, to, g_t[to].prio, why, c->lr);
    rt_guest_backtrace(stderr, c, "    ");
}
/* T99z19 gc2pc_irqnopreempt (Zelda: Collector's Edition NES games: draws outside a frame, the renderer's command thread crashed;
 * very likely also sound breaking up wherever a game mixes in its audio interrupt).  An interrupt callback - the AI/DSP callback that
 * mixes the NES sound, run by hle_audio_poll, also from inside the renderer's frame-start wait (T99y) - was switched out at a loop
 * back-edge of its own code ("long loop with no wait") and another thread ran in the middle of it: here thread 1 drew while the main
 * thread was still inside aurora_begin_frame.  On the console nothing switches threads inside an interrupt handler; the switch now
 * waits until the callback has returned (the scheduler runs then, gc2pc_irqsched).  The starvation turn (hle_starve_check) gets the
 * same rule.  GC2PC_NO_IRQNOPREEMPT=1: as before. */
static int irq_nopreempt(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_IRQNOPREEMPT") == NULL; return on; }
void hle_preempt(Ctx* c) {   /* a long-running loop: hand over to a ready thread of equal or higher priority */
    if (!g_inited || g_sched_off > 0) return;
    if (g_in_irq && irq_nopreempt()) { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[sched] T99z19: a long loop inside an interrupt callback (lr %08x): not switched out (the console does not switch threads inside an interrupt)\n", c->lr); return; }
    int n = next_ready(g_cur);
    /* Lower priority only after 30 ms of spinning without ever waiting: on the console such a loop waits for hardware
     * (the DSP, a flag set by an interrupt) that answers in microseconds; where the host's answer falls short, the
     * rest of the game must keep running rather than starve. */
    if (PRIO_SCHED && n >= 0 && g_t[n].prio > g_t[g_cur].prio && g_t[g_cur].state == 2 && busy_ticks() < 1215000u) return;
    /* T82: an equal-priority thread waits too, unless this thread is spinning on a status call (hle_spin_poll) - the console
     * never switches between threads of one priority until the running one waits or yields.  A plain loop back-edge is
     * ordinary work: Paper Mario TTYD's main thread was switched out in the middle of its display sort (qqsort, which keeps
     * its work arrays in fixed globals) to its disc-manager thread, which sorts with the same function; the main thread's
     * arrays were overwritten and its sort never ended (frozen at the intro).  After 30 ms of running without a wait the
     * old rule applies again, so a loop that waits on another thread of its priority still gets it run.
     * GC2PC_EQUAL_PREEMPT=1: the old behaviour. */
    { extern int g_spin_polling; static int old = -1; if (old < 0) old = getenv("GC2PC_EQUAL_PREEMPT") != NULL;
      /* T83: 250 ms (it was 30 ms, measured from the last switch rather than the last wait): only a loop that really waits on
       * another thread of its priority gets there; a frame of ordinary work never does */
      if (PRIO_SCHED && !old && !g_spin_polling && n >= 0 && g_t[n].prio == g_t[g_cur].prio && g_t[g_cur].state == 2 && busy_ticks() < 10125000u) return; }
    if (n >= 0 && n != g_cur && g_t[g_cur].state == 2 && (!PRIO_SCHED || g_t[n].prio >= g_t[g_cur].prio)) { extern int g_spin_polling; if (!g_spin_polling) preempt_note(c, n, "long loop with no wait"); }
    if (n >= 0 && n != g_cur) { if (!PRIO_SCHED || g_t[n].prio >= g_t[g_cur].prio) g_t[g_cur].forced = 1;   /* the console would not have switched here */ switch_to(n, c); }
}
HLE(OSGetCurrentThread) { tinit(c); RET(g_t[g_cur].gaddr); }
HLE(OSCancelThread) {
    tinit(c); int i = find(ARG(0)); if (i < 0) return;
    g_t[i].state = 3; gsync_exit(i, 0);
    if (i == g_cur) { g_t[i].gone = 1; int n = next_ready(i); if (n < 0) n = 0; switch_to(n, c); os_thread_exit(); }
}
/* T99z91 gc2pc_gxshadow (gx_wrap.cpp): where the game's own GX library keeps its __GXData pointer (an r13-relative variable).  The
 * functions of the game's GX library (named by the converter, replaced or not: their code is still in memory) load it near their
 * start with lwz rX,d(r13); the offset most of them use, whose variable points into main RAM, is the one.  0: not found. */
u32 hle_gxdata_find(Ctx* c) {
    int dv[48]; unsigned dn[48]; int nd = 0;
    for (u32 i = 0; i < g_fname_table_n; i++) {
        const char* n = g_fname_table[i].n; const u32 a = g_fname_table[i].a;
        if (!n || !(n[0] == 'G' && n[1] == 'X') || a < 0x80003000u || a + 48 >= GUEST_RAM_END) continue;
        for (u32 k = 0; k < 12; k++) {
            const u32 w = LD32(a + 4 * k);
            if (w == 0x4e800020u) break;   /* blr: the end of a short function */
            if (w >> 26 != 32 || ((w >> 16) & 31) != 13) continue;
            const int d = (int)(s16)(w & 0xffff); int j = 0;
            while (j < nd && dv[j] != d) j++;
            if (j == nd) { if (nd == 48) break; dv[nd] = d; dn[nd++] = 0; }
            dn[j]++; break;   /* the first r13 load of each function only */
        }
    }
    int best = -1;
    for (int j = 0; j < nd; j++) {
        const u32 v = LD32(c->r[13] + (u32)dv[j]);
        if (v < 0x80000000u || v + 0x208u >= 0x81800000u) continue;
        if (best < 0 || dn[j] > dn[best]) best = j;
    }
    if (best < 0 || dn[best] < 3) return 0;
    return LD32(c->r[13] + (u32)dv[best]);
}
HLE(DefaultSwitchThreadCallback) {}
/* BOOL-less: returns the previous callback (the SDK's default routine when none was set) */
HLE(OSSetSwitchThreadCallback) {
    if (!g_swcb_def) for (u32 i = 0; i < g_fname_table_n; i++) if (g_fname_table[i].n && !strcmp(g_fname_table[i].n, "DefaultSwitchThreadCallback")) { g_swcb_def = g_fname_table[i].a; break; }
    u32 old = g_swcb ? g_swcb : g_swcb_def; g_swcb = ARG(0); RET(old);
}

/* ---------------------------------------------------------------- alarms */
/* One entry per guest OSAlarm (setting an alarm again replaces it).  OSSetPeriodicAlarm and OSCancelAlarm are host
 * functions too: translated, they put the alarm into the SDK's own alarm queue, which no decrementer interrupt ever
 * services - HAL's engine (Kirby Air Ride, Melee) paces its frames with a periodic alarm and waited for it forever.
 * The guest structure is kept as the SDK leaves it (handler +0, fire time +8, period +0x18, start +0x20): games test
 * alarm->handler to see whether an alarm is pending. */
typedef struct { u32 alarm, handler; u64 due, period; int live; } Alarm;
#define MAXAL 64
static Alarm g_al[MAXAL];
static u64 tb_now(void) { return ((u64)rt_mftb_hi() << 32) | rt_mftb_lo(); }
static int alarm_trace(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_ALARMTRACE") != NULL; return t; }
static void alarm_put(u32 al, u32 handler, u64 due, u64 period) {
    if (alarm_trace()) fprintf(stderr, "[alarm] set %08x handler %08x in %.3f ms period %.3f ms\n", al, handler, (double)((s64)(due - tb_now())) / 40500.0, (double)period / 40500.0);
    int k = -1;
    for (int i = 0; i < MAXAL; i++) if (g_al[i].live && g_al[i].alarm == al) { k = i; break; }
    if (k < 0) for (int i = 0; i < MAXAL; i++) if (!g_al[i].live) { k = i; break; }
    if (k < 0) { static unsigned n; if (n++ < 5) fprintf(stderr, "[alarm] too many alarms: %08x dropped\n", al); return; }
    g_al[k] = (Alarm){al, handler, due, period, 1};
    if (al >= 0x80000000u && al < 0x817fffd8u) {
        ST32(al, handler); ST32(al + 8, (u32)(due >> 32)); ST32(al + 12, (u32)due);
        ST32(al + 0x18, (u32)(period >> 32)); ST32(al + 0x1c, (u32)period);
    }
}
HLE(OSCreateAlarm) { memset(GUEST_PTR(ARG(0)), 0, 0x28); for (int i = 0; i < MAXAL; i++) if (g_al[i].live && g_al[i].alarm == ARG(0)) g_al[i].live = 0; }
/* 64-bit arguments go in an odd/even register pair (r5:r6 after the alarm in r3; r4 is skipped), so the handler is r7.
 * (OSSetAlarm used to read the time from r4:r5 and the handler from r6 - the low half of the time - so no alarm
 * handler ever ran: "[hle] guest callback ... is not a function - skipped".) */
#define ARG64(i) (((u64)ARG(i) << 32) | ARG((i) + 1))
HLE(OSSetAlarm) {   /* void OSSetAlarm(alarm r3, OSTime tick r5:r6, handler r7) */
    alarm_put(ARG(0), ARG(4), tb_now() + ARG64(2), 0);
}
HLE(OSSetAbsAlarm) {   /* void OSSetAbsAlarm(alarm r3, OSTime time r5:r6, handler r7) */
    alarm_put(ARG(0), ARG(4), ARG64(2), 0);
}
HLE(OSSetPeriodicAlarm) {   /* void OSSetPeriodicAlarm(alarm r3, OSTime start r5:r6, OSTime period r7:r8, handler r9) */
    u64 start = ARG64(2), period = ARG64(4), now = tb_now();
    if (!period) { alarm_put(ARG(0), ARG(6), start, 0); return; }
    u64 due = start; if (due < now) due += ((now - start) / period + 1) * period;   /* the next start + n*period */
    if (ARG(0) >= 0x80000000u && ARG(0) < 0x817fffd8u) { ST32(ARG(0) + 0x20, ARG(2)); ST32(ARG(0) + 0x24, ARG(3)); }
    alarm_put(ARG(0), ARG(6), due, period);
}
HLE(OSCancelAlarm) {
    if (alarm_trace()) fprintf(stderr, "[alarm] cancel %08x lr=%08x\n", ARG(0), c->lr);
    for (int i = 0; i < MAXAL; i++) if (g_al[i].live && g_al[i].alarm == ARG(0)) g_al[i].live = 0;
    if (ARG(0) >= 0x80000000u && ARG(0) < 0x817fffd8u) ST32(ARG(0), 0);
}
/* T99z44 gc2pc_irqrestore (Pokemon XD: every third frame took ~67 ms since T99z41).  On the console an interrupt handler ends
 * with rfi, which puts back the interrupted code's MSR, interrupts-enabled bit included, whatever the handler did with it.  XD's
 * audio DMA callback (AIRegisterDMACallback 80181be0) and its GX breakpoint callback return with interrupts turned off; here that
 * state stayed with the thread they had interrupted.  The game's idle thread (OSSetIdleFunction: its task loop) then ran with
 * interrupts off for good, so from T99z41 on every interrupt poll on it waited for the 20 ms fall-back and the retrace and
 * audio callbacks came a frame or more late.  The interrupted thread's interrupt state is now put back when a callback returns.
 * GC2PC_NO_IRQRESTORE=1: off. */
void hle_call_guest(Ctx* c, u32 fn, u32 a0, u32 a1, u32 a2, u32 a3) {
    if (!rt_is_func(fn)) { static unsigned n; if (n++ < 10) fprintf(stderr, "[hle] guest callback 0x%08x is not a function - skipped\n", fn); return; }
    static int irqrestore = -1; if (irqrestore < 0) irqrestore = getenv("GC2PC_NO_IRQRESTORE") == NULL;
    const u32 ie0 = hle_int_get();
    Ctx save = *c; c->r[3] = a0; c->r[4] = a1; c->r[5] = a2; c->r[6] = a3; g_in_irq++; rt_call(c, fn); g_in_irq--;
    if (irqrestore && hle_int_get() != ie0) {
        static unsigned nl; if (nl++ < 3) fprintf(stderr, "[irq] T99z44: callback %08x returned with interrupts %s: the interrupted thread's state (%s) is put back, as the console's return from an interrupt does\n", fn, ie0 ? "off" : "on", ie0 ? "on" : "off");
        hle_int_set(ie0);
    }
    u32 r1 = save.r[1]; *c = save; c->r[1] = r1;
    /* gc2pc_irqsched: on the console the scheduler runs when an interrupt handler returns, so a thread of higher priority
     * that the handler woke (OSWakeupThread inside it: a GX breakpoint or draw-done callback feeding a display thread) runs
     * at once, before the interrupted thread goes on.  Here a wake inside a callback only marked the thread ready, and the
     * thread that was interrupted kept running; several callbacks later the display thread woke once for several queued
     * entries and handled one, until the game's ring overflowed ("queue overflow" in Tony Hawk's Pro Skater 3's p_display).
     * GC2PC_NO_IRQSCHED=1 restores the old behaviour. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_IRQSCHED") != NULL; if (!off && !g_in_irq) hle_sched(c); }
}
/* a guest function called for its return value (r3) */
u32 hle_call_guest_ret(Ctx* c, u32 fn, u32 a0) {
    if (!rt_is_func(fn)) return 0;
    Ctx save = *c; c->r[3] = a0; rt_call(c, fn); u32 r = c->r[3];
    u32 r1 = save.r[1]; *c = save; c->r[1] = r1; return r;
}
void hle_card_complete_hook(u32 result); void hle_card_complete_hook2(u32 chan, u32 result);
/* callbacks that real hardware would run from an interrupt (card/DVD completion); run on the next event poll */
typedef struct { u32 fn, a0, a1;  int card, dvd; u64 due; int iss; u32 ep; u64 t_iss; int asked; int rd, rd_e; u32 rd_buf, rd_len, rd_off; int landed; u64 irq_at; u32 bpgen; u32 tokep; } QCb;   /* bpgen: T99b, a GPU-breakpoint callback for that breakpoint generation */   /* rd: T74 read done at completion */
#define QCAP 1024
static QCb g_q[QCAP]; static int g_qn = 0, g_qh = 0;   /* ring: g_qn entries from g_qh */
static int g_queue_card;
static int g_queue_arq;   /* T92: the callback is an ARAM-DMA completion (audio.c ARQPostRequest) */
/* a memory-card completion: its result becomes CARDGetResultCode's answer when the callback fires (and only then) */
/* T99z45 gc2pc_arqnow (Tiger Woods PGA Tour 2005: the EA logo's sound stutters - 16 ms breaks of silence in the voice-over - and the
 * game sometimes stops for seconds on the way into the menus).  TW streams the logo movie's sound into ARAM in 2 KB pieces, several in
 * a row, each through ARQPostRequest with a request taken from a small pool; the request goes back to the pool in the transfer's
 * completion callback, which also marks it done.  The completion was due 0.2 ms after the post (T92), but here the posts come about
 * 0.17 ms apart, so within a burst the pool ran out and TW skipped pieces (ARAM trace: dst ..6880, ..7880 - ..7080 never written),
 * which then played as silence.  And where TW waits for a request with its own interrupt lock held (f_800a3154, spinning on the
 * request's state), a completion that was not yet due at its last interrupt switch never came (the tester's log: no frame for 6.5 s,
 * "queued fn 800a2aac", thread 0 in f_800a3154).  The console's ARAM DMA moves 2 KB in a few tens of microseconds, less than the
 * console's CPU takes to reach its next interrupt switch; here the data is already copied when ARQPostRequest returns.  So an ARQ
 * completion is now due at once: the game's next interrupt switch (OSDisableInterrupts / OSEnableInterrupts / OSRestoreInterrupts)
 * or event poll takes it, never ARQPostRequest itself.  GC2PC_NO_ARQNOW=1: 0.2 ms, as before. */
static int g_queue_arq_now;
void hle_queue_arq_callback2(u32 fn, u32 a0, u32 a1, u32 len) {
    (void)len; static int off = -1; if (off < 0) off = getenv("GC2PC_NO_ARQNOW") != NULL;
    g_queue_arq_now = !off;
    g_queue_arq = 1; hle_queue_callback(fn, a0, a1); g_queue_arq = 0; g_queue_arq_now = 0;
    static unsigned nl; if (!off && nl++ < 1) fprintf(stderr, "[audio] T99z45: ARAM transfers complete at the game's next interrupt switch\n");
}
void hle_queue_arq_callback(u32 fn, u32 a0, u32 a1) { hle_queue_arq_callback2(fn, a0, a1, 0); }
void hle_queue_card_callback(u32 fn, u32 chan, u32 result) { g_queue_card = 1; hle_queue_callback(fn, chan, result); g_queue_card = 0; }
/* An asynchronous DVD transfer: the data is already there, but the request only completes (command block state END,
 * then the callback) at the next event poll, as the drive interrupt would.  Until then DVDGetCommandBlockStatus says
 * BUSY.  It reported done at once, so a game whose file layer polls the block finished the request inside the call that
 * issued it and ran its completion code before the caller had updated its own state (Mario Strikers advanced its
 * stream file position too late: the music was read from the wrong place and played as noise). */
/* A transfer also takes time: 1 ms plus 16 MB/s (the console's drive is slower still).  Completing at the next poll let a
 * chain of reads (each completion issuing the next) finish inside one audio frame, which streaming code does not expect:
 * Super Smash Bros. Melee loads a music block in four 16 KB reads, and when the second block's completion set the voice's
 * loop address in the same AX frame as the first block's AXSetVoiceAddr, the AX library synced only the loop address and
 * never the loop flag, so the music voice stopped at the end of its buffer after a few seconds. */
/* The drive keeps working while the host is busy elsewhere.  A completion is delivered at the first event poll after
 * its due time, and a chained read (issued from that completion's callback) used to start counting only then.  When
 * the host did not poll for a while (presenting a frame, a long stretch of game code), each link of a chain lost that
 * whole gap: Pokemon XD fills an 8-block ring for its intro movies one 4 KB read at a time, its movie player takes
 * 32 KB as soon as the first block is in, and with the fill slowed to a block or two per frame the ring's byte count
 * went below zero; the stream never read again and the TPC logo froze at its first frame.  On the console the drive
 * finishes those reads in a few milliseconds whatever the CPU is doing.  So a read issued while a late completion is
 * being delivered starts at that completion's due time (no more than 100 ms in the past): the drive's own timeline,
 * and a chain catches up within one poll.  GC2PC_DVD_NOCATCHUP turns it off. */
/* A completion is also not delivered to the code that issued the read while that code is still running straight on:
 * it waits until the issuing thread waits (yields, sleeps, hands over, or asks for that transfer's state) or 20 ms
 * have passed.  A general drive-status check does not count: XD polls it every frame, which let the movie ring's first
 * block in before the player looked (r51).  On
 * the console the CPU covers a lot of ground in the 1-2 ms a read takes; here a slow host stretch (a frame drawn by a
 * software GPU, a hitch) between two pieces of game code that expect to run back to back let the drive "finish" in
 * between.  Pokemon XD's stream manager restarts its movie ring and the movie player, a few processes later in the
 * same frame, takes the whole ring as soon as the first block reports in: when a poll between the two delivered that
 * block, the ring's byte count went negative and the movie never read again (r50).  GC2PC_DVD_NOHOLD turns it off. */
static int g_queue_dvd; static u64 g_queue_due;
u32 g_queue_bpgen;   /* T99b: set by hle/extra.c GXEnableBreakPt around hle_queue_callback */
/* T99d: a GPU-breakpoint callback goes ahead of the token callbacks queued since the queue was last delivered.  On the console the command
 * processor meets a breakpoint (CP interrupt) before the pixel engine has finished the commands in front of it and reports the token
 * written just before it (PE interrupt).  NBA Street V3 writes a token, then a frame-ring entry whose breakpoint is right after it:
 * the breakpoint callback runs the entry's job (80235c8c -> its frame-done 80234fb0) and the token callback after it moves the ring on.
 * The host gave the token callback first: the ring moved on before the entry's job ran, and the game waited forever for its frame-done
 * message (one frame, then "not responding").  GC2PC_NO_BPFIRST=1 = old order. */
int g_queue_tok, g_queue_bpfirst; static u32 g_q_epoch = 1;
static u32 g_tok_nq, g_tok_nd, g_tok_lastq, g_tok_lastd;   /* T99f: host token callbacks queued / run, and their last tokens (stall report) */
u32 hle_bp_gen(void);   /* hle/extra.c */
static struct { int rd, e; u32 buf, len, off; } g_queue_rd;   /* T74: the read the completion being queued carries (hle_queue_dvd_read) */
static u64 g_dvd_base;
static void dvd_issuer(QCb* q) {   /* who issued it (reads issued from a completion callback are the drive's own chain: no hold) */
    q->iss = g_dvd_base ? -1 : g_cur; q->ep = g_wait_ep[g_cur]; q->t_iss = rt_tb_real_now();
}
static unsigned g_axgap_ticks; static u64 g_axgap_t;   /* T99z41 gc2pc_axgap: the audio frame count and time at the last disc completion */
static int dvd_axgap(const QCb* q, u64 dnow);
static int dvd_held(const QCb* q, u64 dnow) {
    if (dvd_axgap(q, dnow)) return 1;
    static int off = -1; static u64 hold = 810000u; if (off < 0) { off = getenv("GC2PC_DVD_NOHOLD") != NULL; const char* e = getenv("GC2PC_DVD_HOLDMS"); if (e && atoi(e) > 0) hold = (u64)atoi(e) * 40500u; }   /* GC2PC_DVD_HOLDMS=<ms>: a longer hold for a slow host (the test rig draws with a software GPU); default 20 */
    return !off && q->iss >= 0 && !q->asked && q->iss == g_cur && g_wait_ep[g_cur] == q->ep && dnow - q->t_iss < hold;
}
static u64 tb_now(void);
/* The drive's clock is the wall clock, not the game's timebase: the timebase stands still at the end of a frame the
 * host has not finished in time (rt.c), and the drive must not: in such a frame no read issued after that point could
 * complete before the next retrace, and Pokemon XD's movie ring got one block per frame in the renderer (see above). */
static u64 dvd_clock(void) { return rt_tb_real_now(); }
volatile u64 g_dvd_act;   /* T91: see hle_dvd_active_within_ms */
/* T88: the disc drive of the console.  The old model gave every read 1 ms plus 16 MB/s (16 Mbit/s was meant), started each
 * one the moment it was asked for, and so let any number of reads run at once and finish ten times faster than the real
 * drive.  Games that were written for the real drive's pace (Burnout 2's movie loader, EA's streaming, the loading screens
 * the game's own timing assumes) saw data and completions far earlier than they ever did on the console.  Now:
 *  - one transfer at a time: a read starts when the drive is free (g_drive_free), as on the console;
 *  - the head position matters: continuing right after the last transfer costs no seek, a short jump costs 5 ms and a
 *    long one 40-200 ms (about 130 ms on average over a 1.46 GB disc);
 *  - the rate follows the disc (constant angular velocity): 2.0 MB/s at the inside of the disc to 3.1 MB/s at the outside
 *    (Nintendo's 16-25 Mbit/s);
 *  - 1 ms for the command itself.
 * Loads therefore last as long as they did on the console.  GC2PC_DVD_FASTDRIVE=1 restores the old model. */
static u32 g_dvd_pos_next; static int g_dvd_pos_valid;
static u32 g_drive_head; static u64 g_drive_free;
void hle_dvd_note_pos(u32 disc_off) { g_dvd_pos_next = disc_off; g_dvd_pos_valid = 1; }   /* the disc offset of the read about to be queued */
static int drive_fast(void) { static int f = -1; if (f < 0) f = getenv("GC2PC_DVD_FASTDRIVE") != NULL; return f; }
/* T95: load turbo.  While the picture has been frozen for 250 ms or more (a loading screen that shows nothing new: the game only
 * waits for the disc), reads are done at full host speed (0.2 ms per command, 32 MB/s, no seek) instead of the console's pace.
 * Nothing on screen or in the game's logic can tell the difference except the waiting time: Crash Bandicoot: The Wrath of Cortex
 * read 14 MB in 486 reads behind a frozen picture for 12 s (T88's console-speed drive; the reads before T88 took about 1 s).
 * As soon as frames are presented again (a movie, an animated loading screen, gameplay streaming) the console's pace is back,
 * which is where T88's timing matters (movie players, Burnout 2's loader, EA's streaming).  GC2PC_NO_LOADTURBO=1 = T94. */
static int load_turbo(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_LOADTURBO") != NULL;
    if (off || drive_fast()) return 0;
    extern unsigned hle_ms_without_present(void);
    const int on = hle_ms_without_present() >= 250;
    static int was; static unsigned nlog;
    if (on != was) { was = on; if (nlog++ < 16) fprintf(stderr, "[dvd] T95: picture frozen while loading: disc reads at full speed %s\n", on ? "ON" : "off (frames again)"); }
    return on;
}
unsigned hle_audio_frames_mixed(void);   /* hle/audio.c */
/* T99z41 gc2pc_axgap (Super Smash Bros. Melee: the music stopped after a second or two, at the intro and in matches, while the
 * sound effects went on).  While the load turbo (T95) runs, a read that a disc callback asked for was done within a fraction of a
 * millisecond, so the next callback in a chain could run before the game's audio code had mixed a single frame.  On the console a
 * read takes milliseconds and the audio interrupt (every 5 ms) comes in between.  Melee's music streamer sets up its two voices with
 * the loop flag on when the song's header has arrived, then sets their start/end/loop addresses when the first block has arrived.
 * The SDK hands a voice's loop flag to the DSP only if no single address was changed in the same audio frame, so with both steps
 * in one frame the loop flag never reached the DSP: the voices stopped at the end of the first block and the streamer gave up.
 * Now, while the turbo runs, a completion of a read issued from a disc callback waits until the game has mixed an audio frame
 * since the previous completion (at most 20 ms; only while the game's audio is running).  Loads behind a frozen picture stay far
 * quicker than the console's (about one audio frame per chained read).  GC2PC_NO_AXGAP=1: off. */
static int dvd_axgap(const QCb* q, u64 dnow) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_AXGAP") != NULL;
    if (off || !q->dvd || q->iss != -1 || !load_turbo()) return 0;
    const unsigned t = hle_audio_frames_mixed();
    if (!t || t != g_axgap_ticks || dnow - g_axgap_t >= 810000u) return 0;   /* an audio frame was mixed since, or 20 ms passed */
    return 1;
}
static u64 drive_reserve(u64 base, u32 n, int have_off, u32 off) {
    u64 start = base > g_drive_free ? base : g_drive_free, seek = 0, rate = 2621440u;
    if (load_turbo()) {
        u64 due = start + 8100u + (u64)n * 40500000u / (32u << 20);
        g_drive_free = due; if (have_off) g_drive_head = off + n;
        return due;
    }
    if (have_off) {
        u32 o = off > 0x57058000u ? 0x57058000u : off;
        rate = 2097152u + (u64)1179648u * o / 0x57058000u;
        u64 d = off > g_drive_head ? off - g_drive_head : g_drive_head - off;
        if (d == 0) seek = 0;
        else if (d <= 0x20000u) seek = 202500u;   /* 5 ms */
        else { double f = (double)d / 1.46e9; if (f > 1.0) f = 1.0; seek = (u64)((40.0 + 160.0 * sqrt(f)) * 40500.0); }
    }
    u64 due = start + 40500u + seek + (u64)n * 40500000u / rate;
    g_drive_free = due; if (have_off) g_drive_head = off + n;
    return due;
}
/* T90: after a cancel, the drive is free once the transfers still queued are done (or now): a cancelled read's time is not served */
static void drive_release(void) {
    u64 now = dvd_clock(), last = now;
    for (int i = 0; i < g_qn; i++) { const QCb* q = &g_q[(g_qh + i) % QCAP]; if (q->dvd && q->due > last) last = q->due; }
    if (g_drive_free > last) g_drive_free = last;
}
static u64 dvd_due(u32 result) {
    if (g_legacy_sched) return 0;
    u64 n = (s32)result > 0 ? result : 0, base = dvd_clock();
    if (g_dvd_base && g_dvd_base < base) base = g_dvd_base;
    if (drive_fast()) return base + 40500u + n * 40500000u / (16u << 20);
    int have = g_dvd_pos_valid; g_dvd_pos_valid = 0;
    g_dvd_act = dvd_clock();
    return drive_reserve(base, (u32)n, have, g_dvd_pos_next);
}
/* a synchronous read: how long its thread waits (and the drive is busy) */
u64 hle_dvd_sync_ticks(u32 disc_off, u32 len) {
    if (g_legacy_sched || drive_fast()) return 40500u + (u64)len * 40500000u / (16u << 20);
    u64 now = dvd_clock(), due = drive_reserve(now, len, 1, disc_off); g_dvd_act = due;
    return due > now ? due - now : 0;
}
/* T90: the drive's DMA puts a transfer's bytes in memory when the DRIVE finishes it (its due time), whether or not the game has
 * taken the completion interrupt yet.  T74 wrote them when the callback was delivered, and a callback can be held back (dvd_held,
 * a busy thread, interrupts off) far longer than the transfer took: Spyro, Tak and Rampage then saw their data late, so T76 turned
 * it off and data arrived at the call again.  With the console-speed drive (T88) a read now takes 2-3 ms per 4 KB instead of
 * 0.3 ms, and data arriving at the call reaches a movie player's ring that much earlier than on the console: the Bink players
 * (Madagascar, The Incredibles) decoded the newer bytes as the current frame and crashed through a pointer of 01 bytes, and
 * SpongeBob: The Movie stopped at the end of its first movie.  Now every queued read lands when its due time passes, at the next
 * event poll, interrupt switch or status check, in disc order, and is the default (GC2PC_DVD_EARLYDATA=1 = data at the call). */
/* T91: when the drive last did anything (a read queued or landed), in real timebase ticks: the stall watchdog (main_aurora.cpp)
 * does not take a loading screen with the drive busy for a game stuck waiting on the GPU. */
int hle_dvd_active_within_ms(unsigned ms) { const u64 a = g_dvd_act, now = rt_tb_real_now(); return a && now >= a && now - a <= (u64)ms * 40500u; }
static void land_due_reads(u64 dnow) {
    extern void hle_dvd_finish_read(int e, u32 buf, u32 len, u32 off);
    for (int k = 0; k < g_qn; k++) {
        QCb* e = &g_q[(g_qh + k) % QCAP];
        if (!e->dvd || !e->rd || e->landed) continue;
        if (e->due && dnow < e->due) break;   /* the drive works in order: later transfers are not done either */
        hle_dvd_finish_read(e->rd_e, e->rd_buf, e->rd_len, e->rd_off); e->landed = 1; g_dvd_act = dnow;
    }
}
void hle_dvd_land(void) { if (g_inited && !g_legacy_sched && g_qn) land_due_reads(dvd_clock()); }
void hle_queue_dvd_done(u32 fn, u32 result, u32 block) {
    if (!fn) {   /* no callback: still complete later */
        if (g_qn < QCAP) { QCb q; memset(&q, 0, sizeof q); q.a0 = result; q.a1 = block; q.dvd = 1; q.due = dvd_due(result); dvd_issuer(&q);
            if (g_queue_rd.rd) { q.rd = 1; q.rd_e = g_queue_rd.e; q.rd_buf = g_queue_rd.buf; q.rd_len = g_queue_rd.len; q.rd_off = g_queue_rd.off; }
            g_q[(g_qh + g_qn) % QCAP] = q; g_qn++; }
        return;
    }
    g_queue_dvd = 1; g_queue_due = dvd_due(result); hle_queue_callback(fn, result, block); g_queue_dvd = 0; g_queue_due = 0;
}
/* T74: an asynchronous read's data arrives with its completion, as the drive's DMA does: a transfer's bytes are in
 * memory when the drive reports the transfer done (tens of milliseconds for a large block), not when the read is
 * asked for.  The host wrote them at once, and games that start a read into memory they are still finishing with
 * lost that memory under their feet:
 *  - Burnout 2 issued a 0x24800-byte read over a block whose object it was still using: the object's method table
 *    became texture data and the game called 0x5b0c4228;
 *  - the Bink movie players (Madagascar, Tak, The Incredibles) read the next 4 KB of the movie into ring space the
 *    decoder had not finished with: the decoder read the newer bytes as the current frame's bit stream, took a garbage
 *    run length and filled its own data and the stack with one value (calls to 0x08080808, 0x04040404, 0x02020202).
 * The completion now carries the read (file entry, buffer, length, offset) and does it at delivery, before the command
 * block says END and before the callback.  Returns 0 when the completion cannot be queued (the caller reads at once,
 * as before).  GC2PC_DVD_EARLYDATA=1 restores the old behaviour (extra.c). */
int hle_queue_dvd_read(u32 fn, u32 result, u32 block, int e, u32 buf, u32 len, u32 off) {
    if (g_legacy_sched || !g_inited || g_qn >= QCAP || (fn && !rt_is_func(fn))) return 0;
    int before = g_qn;
    g_queue_rd.rd = 1; g_queue_rd.e = e; g_queue_rd.buf = buf; g_queue_rd.len = len; g_queue_rd.off = off;
    hle_queue_dvd_done(fn, result, block);
    g_queue_rd.rd = 0;
    return g_qn > before;
}
/* DVDCancel / DVDClose on a command block that still has a read in flight: the SDK takes the command off the drive and
 * calls its callback with DVD_RESULT_CANCELED (-3) before the call returns, while the game's object for it is still
 * alive.  Leaving the completion queued delivered a good result later, after the game had freed the object: Bink's
 * stream callback in The Incredibles read its stream pointer out of the freed block, issued a read through the garbage
 * and called a pointer made of 0x01 bytes when the player skipped the intro movie (r50).  GC2PC_NO_DVDCANCEL=1: old. */
void hle_dvd_cancel(Ctx* c, u32 block) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DVDCANCEL") != NULL;
    if (off || g_legacy_sched || !block || !g_inited) return;
    land_due_reads(dvd_clock());   /* T90: transfers the drive already finished keep their data */
    for (int guard = 0; guard < QCAP; guard++) {
        int pick = -1;
        for (int k = 0; k < g_qn; k++) { const QCb* e = &g_q[(g_qh + k) % QCAP]; if (e->dvd && e->a1 == block) { pick = k; break; } }
        if (pick < 0) return;
        QCb q = g_q[(g_qh + pick) % QCAP];
        for (int k = pick; k > 0; k--) g_q[(g_qh + k) % QCAP] = g_q[(g_qh + k - 1) % QCAP];
        g_qh = (g_qh + 1) % QCAP; g_qn--;
        ST32(block + 0x0c, 10);   /* DVD_STATE_CANCELED */
        drive_release();   /* T90: the cancelled transfer no longer holds the drive */
        if (q.fn) hle_call_guest(c, q.fn, (u32)-3, block, 0, 0);
    }
}
/* any disc transfer still in flight (the drive is busy until the last one completes) */
/* The drive is busy while a transfer is still running (its due time), not until the game has taken the completion
 * interrupt: NFL Blitz 2003's disc-error screen suspends every thread and polls DVDGetDriveStatus with interrupts off
 * until the drive is idle, so a finished read whose callback had not been delivered kept it "busy" forever (r49). */
int hle_dvd_any_pending(void) {
    if (g_legacy_sched) return 0;
    u64 now = dvd_clock();
    /* T92: a read that has just been issued is busy whatever its due time says.  A chained read starts at its predecessor's due time (the
     * catch-up above), and when that completion was delivered a few ms late the new read's due time is already past: the status check
     * the game makes right after issuing it said "idle" and the game issued the same read again.  Tak's, SpongeBob: The Movie's and
     * Madagascar's streaming loaders (poll the drive, then issue the next chunk at the current stream position) read a chunk twice
     * and the completion callbacks then advanced the position twice: every second chunk of the movie was skipped and the decoder
     * ran over garbage and wrote zeros across thread structures.  A command is never done within 1 ms of being given on the console.
     * GC2PC_NO_FRESHBUSY=1: old. */
    static int nofb = -1; if (nofb < 0) nofb = getenv("GC2PC_NO_FRESHBUSY") != NULL;
    for (int i = 0; i < g_qn; i++) { const QCb* q = &g_q[(g_qh + i) % QCAP]; if (q->dvd && ((q->due && now < q->due) || (!nofb && !q->landed && now >= q->t_iss && now - q->t_iss < 40500u))) return 1; }
    /* Reporting the drive idle tells the game its transfers are over: a game that waits for idle and then reads the flag
     * its completion callback sets (Burnout's read wrapper: DVDReadAsyncPrio, then DVDGetDriveStatus until 0, then the
     * flag) must find the callback already delivered, so completions the game has now been told about are no longer held
     * back as "not asked" (dvd_held).  Burnout read texture.dic's first block four times, got a stale flag every time and
     * gave up with no texture dictionary (r50).  GC2PC_NO_IDLEFLUSH=1: old. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_IDLEFLUSH") != NULL;
      if (!off) for (int i = 0; i < g_qn; i++) { QCb* q = &g_q[(g_qh + i) % QCAP]; if (q->dvd) q->asked = 1; } }
    return 0;
}
/* T95: a transfer the drive has finished but whose completion the game has not taken yet still keeps the drive busy.
 * On the console the DI interrupt handler takes the finished command off the drive (the SDK's "executing" block), sets it
 * to END and calls the callback in one go, with interrupts off: no code can see "idle" while the callback is still to
 * come.  Here a finished read waits in the queue until an event poll or interrupt switch delivers it, and while the
 * game is inside an interrupt-level callback (alarm, retrace, audio DMA, another completion) nothing is delivered.  A
 * drive-status check made there said "idle" (hle_dvd_any_pending only looks at transfers still running), so the movie
 * streamers that issue their next chunk whenever the drive is idle at the current stream position (Bink's GameCube reader:
 * Tak, Madagascar, The Incredibles, Backyard Baseball 2007, Ed Edd n Eddy...) issued the same chunk again; both completions
 * then advanced the position, every second chunk was skipped and the decoders ran over garbage (crashes 0x04040404,
 * 0x08080808, 0x02020202; logs: the first copy's "at completion" line comes before the second identical request).
 * Called by DVDGetDriveStatus after it tried to deliver what is due: busy while any finished disc completion is still
 * queued.  A completion that stays untaken for 100 ms (a game polling in a loop at interrupt level, which the console
 * would never do) falls back to the old answer with one log line.  GC2PC_NO_UNTAKEN=1: old (T94) behaviour. */
int hle_dvd_untaken(Ctx* c) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_UNTAKEN") != NULL;
    if (off || g_legacy_sched || !g_inited) return 0;
    static u32 s_blk, s_fn; static u64 s_since; static unsigned nlog, ngive;
    u64 now = dvd_clock(); const QCb* f = NULL;
    for (int i = 0; i < g_qn; i++) { const QCb* q = &g_q[(g_qh + i) % QCAP]; if (q->dvd && (!q->due || now >= q->due)) { f = q; break; } }
    if (!f) { s_since = 0; return 0; }
    if (!s_since || f->a1 != s_blk || f->fn != s_fn) { s_blk = f->a1; s_fn = f->fn; s_since = now; }
    if (now - s_since > 4050000u) {   /* 100 ms */
        if (ngive++ < 5) fprintf(stderr, "[dvd] T95: finished read (block %08x, callback %08x) untaken for 100 ms: drive reported idle (irq depth %d, thread %d, lr %08x)\n", f->a1, f->fn, g_in_irq, g_cur, c->lr);
        return 0;
    }
    if (nlog++ < 12) fprintf(stderr, "[dvd] T95: drive busy until the finished read (block %08x, callback %08x) is taken (irq depth %d, thread %d, lr %08x)\n", f->a1, f->fn, g_in_irq, g_cur, c->lr);
    return 1;
}
int hle_dvd_pending(u32 block) {
    if (g_legacy_sched) return 0;   /* the TTYD port's scheduler: completion was always immediate */
    if (g_qn && g_inited) land_due_reads(dvd_clock());   /* T90 */
    for (int i = 0; i < g_qn; i++) { QCb* q = &g_q[(g_qh + i) % QCAP]; if (q->dvd && q->a1 == block) { q->asked = 1; return 1; } }   /* asking for this transfer is waiting for it */
    return 0;
}
void hle_queue_callback(u32 fn, u32 a0, u32 a1) {
    if (!fn) return;
    if (!rt_is_func(fn)) {   /* a callback argument that is not code (e.g. a misidentified SDK variant passed a data pointer there): never jump to it */
        static unsigned n; if (n++ < 10) fprintf(stderr, "[hle] callback 0x%08x is not a function - ignored\n", fn);
        return;
    }
    if (g_qn < QCAP) { QCb q; memset(&q, 0, sizeof q); q.fn = fn; q.a0 = a0; q.a1 = a1; q.card = g_queue_card; q.bpgen = g_queue_bpgen; q.tokep = g_queue_tok ? g_q_epoch : 0; if (g_queue_tok) { g_tok_nq++; g_tok_lastq = a0; } q.dvd = g_queue_dvd; q.due = g_queue_dvd ? g_queue_due : 0; if (q.dvd) dvd_issuer(&q);
        if (g_queue_arq) { const u64 now = dvd_clock(); q.irq_at = g_queue_arq_now ? (now ? now : 1) : now + 8100u; }   /* T99z45 gc2pc_arqnow: due at once */   /* T92: an ARAM transfer of a few KB is done after ~0.2 ms; the game's next interrupt switch takes the completion (GC2PC_NO_ARQIRQ: only the event poll does) */
        if (q.dvd && g_queue_rd.rd) { q.rd = 1; q.rd_e = g_queue_rd.e; q.rd_buf = g_queue_rd.buf; q.rd_len = g_queue_rd.len; q.rd_off = g_queue_rd.off; }
        int at = g_qn;
        if (g_queue_bpfirst) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BPFIRST") != NULL;
            if (!off) while (at > 0 && g_q[(g_qh + at - 1) % QCAP].tokep == g_q_epoch) at--;
            if (at < g_qn) { static unsigned nl; if (nl++ == 0) fprintf(stderr, "[gx] T99d: a GPU breakpoint callback runs before the token callbacks of the commands just in front of it (as on the console)\n"); } }
        for (int k = g_qn; k > at; k--) g_q[(g_qh + k) % QCAP] = g_q[(g_qh + k - 1) % QCAP];
        g_q[(g_qh + at) % QCAP] = q; g_qn++; }
    else { static unsigned n; if (n++ < 10) fprintf(stderr, "[hle] callback queue full: %08x dropped\n", fn); }
}
/* T88: what the game's timers and queued interrupts look like (called once when no frame has been presented for 3 s, vi_dvd_pad.c).
 * SSX 3 stops at frame 512 in a loop that waits for a counter that a 100 Hz alarm handler advances; this shows whether the alarm is
 * still live and due, how many interrupt callbacks are queued, and the retrace count. */
void hle_dump_timers(u32 retraces, u32 presents) {
    u64 now = tb_now();
    fprintf(stderr, "[stall] no frame presented for 3 s: retraces %u presents %u timebase %llu queued callbacks %d\n", retraces, presents, (unsigned long long)now, g_qn);
    for (int i = 0; i < MAXAL; i++) if (g_al[i].live)
        fprintf(stderr, "[stall]   alarm %08x handler %08x due in %.3f ms period %.3f ms\n", g_al[i].alarm, g_al[i].handler, (double)((s64)(g_al[i].due - now)) / 40500.0, (double)g_al[i].period / 40500.0);
    for (int i = 0; i < g_qn && i < 8; i++) { const QCb* q = &g_q[(g_qh + i) % QCAP]; fprintf(stderr, "[stall]   queued fn %08x dvd %d card %d\n", q->fn, q->dvd, q->card); }
    { extern void hle_vi_cb_info(u32*, u32*, u32*); u32 pre, post, np; hle_vi_cb_info(&pre, &post, &np);   /* T99f */
      fprintf(stderr, "[stall]   token callbacks queued %u (last %04x) run %u (last %04x); retrace callbacks pre %08x post %08x (post run %u times)\n",
              g_tok_nq, g_tok_lastq & 0xffffu, g_tok_nd, g_tok_lastd & 0xffffu, pre, post, np);
      for (int k = 0; k < g_nt; k++) fprintf(stderr, "[stall]   thread %d: state %d priority %d queue %08x\n", k, g_t[k].state, g_t[k].prio, g_t[k].sleep_q); }
    { extern void hle_vgpu_dump(void); hle_vgpu_dump(); }   /* T99z3 */
}
static void (*g_retrace_cb_hook)(Ctx*);
void hle_audio_poll(Ctx* c);
void hle_vi_poll(Ctx* c);
/* Device interrupts that must not arrive before the code that caused them has moved on: the GPU's "draw done" comes
 * when the GPU gets there, not at the instruction that asked for it (Mario Golf queues its frame record after the
 * request and panicked "queue empty" when the interrupt was taken at once).  Held for 0.5 ms of guest time. */
#define DEFQ 64
static struct { u32 fn, irq, ctx; u64 due; } g_defq[DEFQ]; static int g_defn;
static u64 tb_now(void);
void hle_defer_irq(u32 fn, u32 irq, u32 ctx) {
    if (g_defn >= DEFQ) return;
    g_defq[g_defn].fn = fn; g_defq[g_defn].irq = irq; g_defq[g_defn].ctx = ctx; g_defq[g_defn].due = tb_now() + 20250u; g_defn++;
}
/* A synchronous disc read keeps its thread waiting for the transfer, and the console runs other threads meanwhile.  The
 * host has the data at once, so the reading thread went straight on: Luigi's Mansion's loader job read the file-select
 * data and used an object the main thread sets up in those frames, before the main thread had run, and called through
 * a stale pointer (rt_call: no function at 0x80000000).  So a synchronous read lasts as long as the async ones do (see
 * dvd_due) whenever another thread is ready to use the time; with nothing else ready it returns at once (no slowdown). */
#define TIMED_KEY 0xffff0002u
static u64 tb_now(void);
void hle_busy_wait(Ctx* c, u64 ticks) {
    if (!g_inited || !PRIO_SCHED || g_legacy_sched || g_in_irq || g_sched_off > 0) return;
    if (next_ready(g_cur) < 0) return;
    u64 due = tb_now() + ticks; int me = g_cur;
    while (tb_now() < due) { g_t[me].wake_at = due; hle_wait_on(c, TIMED_KEY); if (next_ready(g_cur) < 0) break; }
    g_t[me].wake_at = 0;
}
static void wake_timed(void) {
    u64 now = tb_now();
    for (int i = 0; i < g_nt; i++) if (g_t[i].state == 4 && g_t[i].sleep_q == TIMED_KEY && g_t[i].wake_at && now >= g_t[i].wake_at) { g_t[i].sleep_q = 0; g_t[i].state = g_t[i].suspend > 0 ? 1 : 2; }
}
/* the interrupt callbacks that are due, in order (dvd_only: just the disc completions) */
static void deliver_queue(Ctx* c, int dvd_only) {
    if (!dvd_only) { g_q_epoch++; if (!g_q_epoch) g_q_epoch = 1; }   /* T99d: what is queued from now on is a new burst */
    static int strict = -1; if (strict < 0) strict = getenv("GC2PC_QUEUE_STRICT") != NULL;   /* old behaviour, to compare */
    u64 dnow = dvd_clock();
    land_due_reads(dnow);   /* T90 */
    for (int guard = 0; g_qn > 0 && guard < 4 * QCAP; guard++) {
        int pick = -1, dvd_busy = 0;
        for (int k = 0; k < g_qn; k++) {
            const QCb* e = &g_q[(g_qh + k) % QCAP];
            if (strict && dvd_busy) break;
            if (dvd_only == 2) { if (!e->dvd && !(e->irq_at && dnow >= e->irq_at)) continue; }
            else if (dvd_only && !e->dvd) continue;
            if (e->dvd) { if (dvd_busy || (e->due && dnow < e->due) || dvd_held(e, dnow)) { dvd_busy = 1; continue; } }
            pick = k; break;
        }
        if (pick < 0) break;
        QCb q = g_q[(g_qh + pick) % QCAP];
        for (int k = pick; k > 0; k--) g_q[(g_qh + k) % QCAP] = g_q[(g_qh + k - 1) % QCAP];   /* keep the rest in order */
        g_qh = (g_qh + 1) % QCAP; g_qn--;
        if (q.tokep) { g_tok_nd++; g_tok_lastd = q.a0; }   /* T99f */
        if (q.card) hle_card_complete_hook2(q.a0, q.a1);   /* T62: a0 = the card slot */
        { static int lt = -1; if (lt < 0) lt = getenv("GC2PC_DVDLAT") != NULL;
          if (lt && q.dvd) fprintf(stderr, "[dvdlat] block %08x late %.2f ms (now %.1f ms) qn=%d thread %d iss %d asked %d ep %u/%u dvd_only %d lr %08x\n", q.a1, q.due ? (double)(s64)(dnow - q.due) / 40500.0 : -1.0, (double)dnow / 40500.0, g_qn, g_cur, q.iss, q.asked, q.ep, q.iss >= 0 ? g_wait_ep[q.iss] : 0, dvd_only, c->lr); }
        if (q.rd && !q.landed) { extern void hle_dvd_finish_read(int e, u32 buf, u32 len, u32 off); hle_dvd_finish_read(q.rd_e, q.rd_buf, q.rd_len, q.rd_off); }   /* T74: the data arrives now (T90: unless the drive already put it there) */
        if (q.dvd && q.a1) ST32(q.a1 + 0x0c, 0);   /* command block: DVD_STATE_END */
        if (q.dvd) { g_axgap_ticks = hle_audio_frames_mixed(); g_axgap_t = dnow; }   /* T99z41 gc2pc_axgap */
        /* T99b: a breakpoint callback whose breakpoint the game moved or turned off before it was delivered: the GPU never stopped there */
        if (q.bpgen) { extern void hle_bpcb_note(u32 fn, u32 gen, int dropped); hle_bpcb_note(q.fn, q.bpgen, q.bpgen != hle_bp_gen()); }   /* T99z5: stall report history */
        if (q.bpgen && q.bpgen != hle_bp_gen()) { static unsigned nl; if (nl++ == 0) fprintf(stderr, "[gx] T99b: a GPU breakpoint was moved before the GPU reached it: its callback is not run (as on the console)\n"); continue; }
        if (q.fn) {
            static int nocatch = -1; if (nocatch < 0) nocatch = getenv("GC2PC_DVD_NOCATCHUP") != NULL;
            u64 prev = g_dvd_base;
            if (q.dvd && q.due && !nocatch) { u64 b = q.due; if (dnow > b + 4050000u) b = dnow - 4050000u; g_dvd_base = b; }
            { static int cl = -1; static u32 ca[6]; static int cn; static unsigned nl;   /* diagnostics: GC2PC_CBLOG=e0000c44,e0000c48 lists each delivered interrupt callback with these guest words before and after */
              if (cl < 0) { const char* e = getenv("GC2PC_CBLOG"); cl = e != NULL; if (e) for (const char* z = e; *z && cn < 6;) { char* en; unsigned long a = strtoul(z, &en, 16); if (en == z) break; ca[cn++] = (u32)a; z = (*en == ',') ? en + 1 : en; } }
              if (cl && nl < 40000 && (!getenv("GC2PC_CBFN") || (u32)strtoul(getenv("GC2PC_CBFN"), NULL, 16) == q.fn)) { nl++; fprintf(stderr, "[cb] t=%.0fms %s fn %08x(%08x,%08x) thread %d:", (double)rt_tb_real_now() / 40500.0, q.dvd ? "dvd" : "irq", q.fn, q.a0, q.a1, g_cur); for (int i = 0; i < cn; i++) fprintf(stderr, " %08x", LD32(ca[i]));
                hle_call_guest(c, q.fn, q.a0, q.a1, 0, 0); fprintf(stderr, " ->"); for (int i = 0; i < cn; i++) fprintf(stderr, " %08x", LD32(ca[i])); fprintf(stderr, "\n"); }
              else hle_call_guest(c, q.fn, q.a0, q.a1, 0, 0); }
            g_dvd_base = prev;
        }
    }
}
/* Interrupts are taken whenever they are enabled, not only where the host happens to poll.  A game that runs a long
 * stretch of code without a wait or a hot loop (Pokemon XD's process list: 13 ms in the renderer) never polled, and
 * a read the drive had finished stayed undelivered until after the movie player had looked at the ring, which then
 * had a block too few.  The SDK's interrupt switches are where an enabled interrupt would have been taken by then:
 * disc completions that are due are delivered there (outside interrupt handlers; GC2PC_DVD_NOIRQPOINT turns it off). */
void hle_dvd_irq_point(Ctx* c) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_DVD_NOIRQPOINT") != NULL;
    if (off || !g_qn || g_in_irq || g_legacy_sched || !g_inited) return;
    static THREAD_LOCAL int busy; if (busy) return;
    u64 dnow = dvd_clock(); int due = 0;
    land_due_reads(dnow);   /* T90 */
    for (int k = 0; k < g_qn; k++) { const QCb* e = &g_q[(g_qh + k) % QCAP]; if (e->dvd) { due = (!e->due || dnow >= e->due) && !dvd_held(e, dnow); break; } }
    int mode = 1;
    { static int noarq = -1; if (noarq < 0) noarq = getenv("GC2PC_NO_ARQIRQ") != NULL;   /* T92 */
      if (!due && !noarq) for (int k = 0; k < g_qn; k++) { const QCb* e = &g_q[(g_qh + k) % QCAP]; if (!e->dvd && e->irq_at && dnow >= e->irq_at) { due = 1; mode = 2; break; } } }
    if (!due) return;
    busy = 1; deliver_queue(c, mode); busy = 0;
}
/* T96 (trial): the guest's audio keeps playing while the renderer makes the game thread wait.  aurora_begin_frame blocks until the GPU
 * has a frame slot free; a frame that needs new shader pipelines (the first frame of NFL Blitz 2003's logo movies, its "coaching tips"
 * loading screen) kept the game thread there for 1.3-2.1 s (gpu+vsync wait max 1308 / 2130 / 1617 ms).  The game's sound is mixed
 * only when its audio interrupt runs on that thread, so the speakers ran dry and the sound broke up.  Aurora's wait loops now call
 * gc2pc_render_wait_hook (CMakeLists "gc2pc_waitaudio"): once a present has waited 10 ms, the audio interrupt runs every 4 ms of
 * waiting (hle_audio_poll: only up to ~40 ms of queued sound, as at any other poll), as an interrupt (no thread switch inside it).
 * Only for presents made on a guest thread with its context (hle_present_ctx).
 * T97: switched OFF by default after NFL Blitz 2003 crashed at boot inside it (access violation in the fiber switch its audio callback makes);
 * GC2PC_WAITAUDIO=1 turns it on.  The function stays because Aurora's patched frame.cpp calls it. */
static THREAD_LOCAL Ctx* t_present_ctx; static THREAD_LOCAL u64 t_wait_start, t_wait_last; static THREAD_LOCAL int t_wait_busy;
static volatile int g_hook_active;   /* any host thread: the guest code run from the hook may hand over to another */
void hle_present_ctx(Ctx* c) { if (g_hook_active) return; t_present_ctx = c; t_wait_start = 0; }   /* T99y: a retrace reached from inside the hook leaves the hook's present alone */
/* T99y: ON again, but only while the frontend waits in aurora_begin_frame for a free frame slot (g_render_wait_ok, set by
 * platform_aurora.cpp around that one call).  The T96 version ran from every renderer wait, including the ones inside
 * aurora_end_frame while the frame's GX commands are being processed and textures uploaded; the game's audio code then ran in the
 * middle of that (NFL Blitz 2003 crashed at boot).  At the frame-slot wait the previous frame is handed over and the next has not
 * started.  Blitz's 1-1.3 s waits there drained the 80 ms sound buffer: loud breaks in menus and loading screens, then a burst refill
 * that rushed its movie clock (boot videos too fast).  GC2PC_NO_WAITAUDIO=1 = off (as T97..T99x). */
volatile int g_render_wait_ok;
/* T99y: the game's audio code run from the hook can reach a retrace, and the retrace would present the next frame: a present inside
 * the renderer's own wait (the rig showed frame 2 presented from inside frame 1's wait; in the renderer that re-enters Aurora,
 * very likely T97's crash).  While the hook runs, vi_present (vi_dvd_pad.c) leaves the frame queued for a later retrace. */
int hle_in_render_wait(void) { return g_hook_active; }
void gc2pc_render_wait_hook(void) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_WAITAUDIO") != NULL;
    Ctx* c = t_present_ctx;
    if (off || !g_render_wait_ok || !c || t_wait_busy || g_legacy_sched || !g_inited) return;
    const u64 now = rt_tb_real_now();
    if (!t_wait_start) { t_wait_start = now; t_wait_last = now; return; }
    if (now - t_wait_start < 405000u || now - t_wait_last < 162000u) return;   /* 10 ms waited, then every 4 ms */
    t_wait_last = now; t_wait_busy = 1; g_hook_active = 1;
    { static unsigned nl; if (nl++ < 3) fprintf(stderr, "[audio] T99y: the renderer has kept the game waiting %.0f ms at the start of a frame: game audio keeps running meanwhile\n", (double)(now - t_wait_start) / 40500.0); }
    g_in_irq++; hle_audio_poll(c); g_in_irq--;
    t_wait_busy = 0; g_hook_active = 0;
}
void hle_poll_events(Ctx* c) {
    { static int h = -1; static u64 last; static u32 lastlr; static int lastthr; if (h < 0) h = getenv("GC2PC_HITCH") != NULL;   /* diagnostics: stretches without an event poll */
      if (h) { u64 now = rt_tb_real_now(); if (last && now - last > 405000u) fprintf(stderr, "[hitch] %.1f ms without a poll: thread %d lr %08x -> thread %d lr %08x\n", (double)(now - last) / 40500.0, lastthr, lastlr, g_cur, c->lr); last = now; lastlr = c->lr; lastthr = g_cur; } }
    { static int w = -1; static u32 wa[8], wv[8]; static int wn; static unsigned nl;   /* diagnostics: GC2PC_WATCH=e0000c44,804e6c08 reports changes of these guest words (seen at each event poll) */
      if (w < 0) { const char* e = getenv("GC2PC_WATCH"); w = e != NULL; if (e) for (const char* q = e; *q && wn < 8;) { char* en; unsigned long a = strtoul(q, &en, 16); if (en == q) break; wa[wn] = (u32)a; wv[wn] = LD32(wa[wn]); wn++; q = (*en == ',') ? en + 1 : en; } }
      if (w) for (int i = 0; i < wn; i++) { u32 v = LD32(wa[i]); if (v != wv[i]) { if (nl++ < 600) fprintf(stderr, "[watch] t=%.0fms %08x: %08x -> %08x (thread %d, lr %08x)\n", (double)rt_tb_real_now() / 40500.0, wa[i], wv[i], v, g_cur, c->lr); wv[i] = v; } } }
    wake_timed();
    if (g_qn && !g_legacy_sched) land_due_reads(dvd_clock());   /* T90 */
    hle_vi_poll(c);
    { extern void hle_gbp_poll(Ctx* c); hle_gbp_poll(c); }   /* T99z69: the Game Boy Player add-on's stream events */
    { extern void hw_pe_flush(void); hw_pe_flush(); }
    u64 now = tb_now();
    if (g_defn && now >= g_defq[0].due) {
        u32 fn = g_defq[0].fn, irq = g_defq[0].irq, cx = g_defq[0].ctx;
        memmove(&g_defq[0], &g_defq[1], (size_t)(g_defn - 1) * sizeof g_defq[0]); g_defn--;
        hle_queue_callback(fn, irq, cx);
    }
    for (int i = 0; i < MAXAL; i++) if (g_al[i].live && now >= g_al[i].due) {
        u32 al = g_al[i].alarm, h = g_al[i].handler;
        if (g_al[i].period) {   /* periodic: next due time; a host that fell far behind skips the missed ones */
            g_al[i].due += g_al[i].period;
            if (g_al[i].due + 8 * g_al[i].period < now) g_al[i].due = now + g_al[i].period;
        } else {
            g_al[i].live = 0;
            if (al >= 0x80000000u && al < 0x817fffd8u) ST32(al, 0);   /* the SDK clears alarm->handler before calling it */
        }
        if (alarm_trace()) fprintf(stderr, "[alarm] fire %08x handler %08x (thread %d)\n", al, h, g_cur);
        hle_call_guest(c, h, al, 0, 0, 0);
    }
    /* Disc completions arrive in order, as the drive works, but only among themselves: a read still in flight must not
     * hold back the other devices' interrupts queued behind it.  Pokémon XD sets "draw done" after each frame and waits
     * for its callback; while a file was streaming the callback sat behind the read, the game's 3-retrace timeout reset
     * the GPU every frame, and the loads between logos took minutes (r42-r47). */
    { static int qd = -1; static unsigned np, nl; if (qd < 0) qd = getenv("GC2PC_QDUMP") != NULL;   /* diagnostics: GC2PC_QDUMP=1 prints the queued interrupt callbacks (fn, disc?, due - now in ms, held?, asked?, issuing thread) about once a second while any are queued */
      extern u64 rt_host_us(void); static u64 lastus; if (qd && g_qn && rt_host_us() - lastus > 1000000u && nl < 400) { lastus = rt_host_us(); np++; nl++; u64 dn = dvd_clock(); fprintf(stderr, "[qdump] cur thread %d qn=%d:", g_cur, g_qn); for (int k = 0; k < g_qn && k < 6; k++) { const QCb* e = &g_q[(g_qh + k) % QCAP]; fprintf(stderr, " {fn %08x dvd %d due %.1fms held %d asked %d iss %d blk %08x}", e->fn, e->dvd, e->due ? (double)((s64)(e->due - dn)) / 40500.0 : 0.0, e->dvd ? dvd_held(e, dn) : 0, e->asked, e->iss, e->a1); } fprintf(stderr, "\n"); } }
    deliver_queue(c, 0);
    if (g_retrace_cb_hook) g_retrace_cb_hook(c);
    hle_audio_poll(c);
    hle_sched(c);   /* an interrupt callback may have readied a higher-priority thread */
}

HLE(OSInitThreadQueue) { ST32(ARG(0), 0); ST32(ARG(0) + 4, 0); }

/* ---------------------------------------------------------------- game task schedulers (stack switching)
 * Some engines run their own tasks inside one OSThread: a yield routine stores r1 and the return address into the
 * current task, loads another task's r1 and return address and returns (Pokémon Colosseum / XD).  A translated
 * function can only return to its own C caller, so each guest task gets a host thread that holds its C stack:
 * the switching task parks itself under the stack it saved, and the task owning the new stack resumes (or starts at
 * the loaded return address the first time).  Exactly one task runs at a time; registers carry over as on hardware. */
typedef struct Coro { u32 key; Ctx* ctx; int go; int used; u32 target; os_thread th; u32 gctx; u32 resume; u32 jb; int hasbase; jmp_buf base; } Coro;   /* jb, base: T99z46 rt_jmp_task */
#define MAXCORO 64
static Coro g_coro[MAXCORO];
static os_mutex g_cm;
#ifdef _WIN32
static os_cond g_ccv = CONDITION_VARIABLE_INIT;
static INIT_ONCE g_cm_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK cm_init_cb(PINIT_ONCE o, PVOID p, PVOID* x) { (void)o; (void)p; (void)x; os_mutex_init(&g_cm); return TRUE; }
static void cm_init(void) { InitOnceExecuteOnce(&g_cm_once, cm_init_cb, NULL, NULL); }
#else
static os_cond g_ccv = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_cm_once = PTHREAD_ONCE_INIT;
static void cm_init_cb(void) { os_mutex_init(&g_cm); }
static void cm_init(void) { pthread_once(&g_cm_once, cm_init_cb); }
#endif
static Coro* coro_find(u32 sp, const Coro* not_me) {   /* the parked task whose saved stack is (close to) sp */
    Coro* best = 0; u32 bd = 0x400;
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx && &g_coro[i] != not_me) {
        u32 k = g_coro[i].key, d = k > sp ? k - sp : sp - k;
        if (d < bd) { bd = d; best = &g_coro[i]; }
    }
    return best;
}
static Coro* coro_slot(void) { for (int i = 0; i < MAXCORO; i++) if (!g_coro[i].used) { memset(&g_coro[i], 0, sizeof g_coro[i]); g_coro[i].used = 1; return &g_coro[i]; } return 0; }
static OS_THREAD_RET coro_main(void* p) {
    Coro* me = (Coro*)p;
    os_mutex_lock(&g_cm); while (!me->go) os_cond_wait(&g_ccv, &g_cm); me->go = 0; os_mutex_unlock(&g_cm);
    Ctx* c = me->ctx; volatile u32 entry = me->target;
    if (setjmp(me->base)) entry = me->target;   /* T99z46: a new game task started on this task's stack (rt_jmp_task) */
    me->hasbase = 1;
    rt_call(c, entry);
    /* the task's function returned: on hardware its blr goes to the return address in its first frame - typically the
     * engine's task-exit routine, which hands the CPU back to the scheduler (Pokemon Colosseum).  Continue there. */
    for (int k = 0; k < 256 && c->lr >= 0x80000000u && c->lr < GUEST_RAM_END && rt_is_func(c->lr); k++) {
        u32 t = c->lr; if (k < 4) fprintf(stderr, "[task] task started at %08x returned to %08x: continuing there\n", entry, t);
        rt_call(c, t);
    }
    fprintf(stderr, "[task] task started at %08x returned; it is parked for good\n", entry);
    os_mutex_lock(&g_cm); me->key = 0xffffffffu; for (;;) os_cond_wait(&g_ccv, &g_cm);
    OS_THREAD_RETURN;
}
/* called where a translated function returns (target = lr) or jumps (target = ctr) with a stack that is not the one it
 * was entered with.  sp0/lr0: r1 and lr on entry to that function. */
void rt_backedge_poll(Ctx* c);
int rt_is_func(u32 addr);
/* a game scheduler that only switches its own tasks never reaches a loop back-edge or an OS wait: what an interrupt
 * (retrace, alarm, DVD) would have done meanwhile happens here instead (Pokemon Colosseum's tasks wait for a retrace
 * flag set by the VI callback, which never fired) */
/* only while the game has interrupts enabled: a scheduler that switches inside its own critical section (Mario Superstar
 * Baseball's loader checks its queue and suspends itself with interrupts off) must not be preempted there, or a wake-up
 * from another thread lands between the check and the suspend and is lost (both loader threads stayed suspended) */
static void task_switch_poll(Ctx* c) { static THREAD_LOCAL unsigned n; if (!(++n & 15u) && hle_int_get()) rt_backedge_poll(c); }
void rt_stack_switch(Ctx* c, u32 sp0, u32 lr0, u32 target) {
    static unsigned nlog = 0;
    task_switch_poll(c);
    cm_init();
    u32 to = c->r[1];
    os_mutex_lock(&g_cm);
    Coro* self = 0;
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx == c) { self = &g_coro[i]; break; }
    if (!self) { self = coro_slot(); if (!self) { os_mutex_unlock(&g_cm); fprintf(stderr, "[task] too many tasks\n"); rt_call(c, target); return; } self->ctx = c; }
    self->key = sp0;   /* where this task will be found again: near the stack it saved */
    Coro* next = coro_find(to, self);
    { static int tr = -1; static unsigned nt; if (tr < 0) tr = hle_trace_on() != 0; if (tr && nt++ < 200) fprintf(stderr, "[task] switch %d -> %d: stack %08x -> %08x, continue at %08x\n", (int)(self - g_coro), next ? (int)(next - g_coro) : -1, sp0, to, target); }
    if (next) { *next->ctx = *c; next->ctx->rsn = 0; next->target = target; next->go = 1; }
    else {
        next = coro_slot();
        if (!next) { os_mutex_unlock(&g_cm); fprintf(stderr, "[task] too many tasks\n"); rt_call(c, target); return; }
        next->ctx = (Ctx*)calloc(1, sizeof(Ctx)); *next->ctx = *c; next->ctx->rsn = 0; next->key = to; next->target = target; next->go = 1;
        if (nlog++ < 16) fprintf(stderr, "[task] new task: stack %08x, starts at %08x\n", to, target);
        os_thread_start(&next->th, coro_main, next);
    }
    os_cond_broadcast(&g_ccv);
    while (!self->go) os_cond_wait(&g_ccv, &g_cm);
    self->go = 0;
    u32 resume = self->target;
    os_mutex_unlock(&g_cm);
    /* resumed: *c holds the registers the switching task left (this task's r1 and its resume address loaded).  If
     * that address is where this function's caller continues, returning is the same as jumping there; otherwise run
     * it (a trampoline that unwinds a frame, for instance) before returning. */
    if (resume != lr0 && !rt_is_func(resume)) {
        /* not a function entry: the return address of a game setjmp call (Mario Party 4's gcsetjmp in HuPrcCall).  The
         * function that made that call is the one that called this stack switcher: it jumps there (rt_ctx_resume). */
        os_mutex_lock(&g_cm); self->resume = resume; os_mutex_unlock(&g_cm);
        return;
    }
    if (resume != lr0) {
        rt_call(c, resume);
        /* that was a jump: when it returns, the CPU continues at the return address it left (a new task started on a
         * finished task's stack returns into the engine's task-exit routine, not into the old task's frames - Pokemon
         * Colosseum returned through stale frames to a garbage address and its main thread stopped).  Back at this
         * function's own caller (lr0) returning is the same as jumping there. */
        for (int k = 0; k < 64 && c->lr != lr0 && c->lr >= 0x80000000u && c->lr < GUEST_RAM_END && rt_is_func(c->lr); k++) { u32 t = c->lr; rt_call(c, t); }
    }
}
/* ---------------------------------------------------------------- game fibers (OSSaveContext / OSLoadContext)
 * Some engines switch their own tasks inside one OSThread with the SDK context calls instead of OS threads:
 *     if (OSSaveContext(&cur->ctx) == 0) OSLoadContext(&next->ctx);   // ... resumed here, OSSaveContext "returns" 1
 * (Crash Tag Team Racing's fiber scheduler).  On hardware OSLoadContext never returns: the CPU continues at the
 * loaded srr0 on the loaded stack.  Here every fiber gets a host thread holding its C stack (the same mechanism as
 * the stack-switching schedulers above): OSSaveContext records which fiber owns a context, and OSLoadContext parks
 * the calling fiber and either resumes the fiber that saved that context (its OSLoadContext call returns and the
 * translated code jumps to the save point, see rt_ctx_resume) or starts a new fiber at the context's srr0 (a
 * context prepared with OSInitContext). */
static Coro* coro_of(Ctx* c) {
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx == c) return &g_coro[i];
    Coro* s = coro_slot(); if (s) { s->ctx = c; s->key = 0xffffffffu; }
    return s;
}
static void ctx_from_guest(Ctx* d, u32 a) {   /* the integer state OSSaveContext / OSInitContext left in an OSContext */
    for (int i = 0; i < 32; i++) d->r[i] = LD32(a + 4 * i);
    mtcrf(d, 0xff, LD32(a + 0x80)); d->lr = LD32(a + 0x84); d->ctr = LD32(a + 0x88); set_xer(d, LD32(a + 0x8c));
    for (int i = 1; i < 8; i++) d->gqr[i] = LD32(a + 0x1a4 + 4 * i);
}
HLE(OSSaveContext) {
    u32 a = ARG(0);
    for (int i = 0; i < 32; i++) ST32(a + 4 * i, c->r[i]);
    ST32(a + 0x0c, 1);   /* r3: the save point sees 1 when the context is loaded again */
    ST32(a + 0x80, get_cr(c)); ST32(a + 0x84, c->lr); ST32(a + 0x88, c->ctr); ST32(a + 0x8c, get_xer(c));
    for (int i = 1; i < 8; i++) ST32(a + 0x1a4 + 4 * i, c->gqr[i]);
    ST32(a + 0x198, c->lr); ST32(a + 0x19c, c->msr | 0x2000u);   /* srr0 = where OSSaveContext returns */
    if (find(a) >= 0) { RET(0); return; }   /* an OSThread's own context (the SDK scheduler, replaced by this file) */
    cm_init(); os_mutex_lock(&g_cm);
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].gctx == a) g_coro[i].gctx = 0;
    Coro* me = coro_of(c); if (me) me->gctx = a;
    os_mutex_unlock(&g_cm);
    RET(0);
}
static OS_THREAD_RET fiber_main(void* p) {
    Coro* me = (Coro*)p;
    os_mutex_lock(&g_cm); while (!me->go) os_cond_wait(&g_ccv, &g_cm); me->go = 0; os_mutex_unlock(&g_cm);
    rt_call(me->ctx, me->target);
    fprintf(stderr, "[fiber] fiber started at %08x returned; it is parked for good\n", me->target);
    os_mutex_lock(&g_cm); me->gctx = 0; for (;;) os_cond_wait(&g_ccv, &g_cm);
    OS_THREAD_RETURN;
}
HLE(OSLoadContext) {
    u32 a = ARG(0); static unsigned nlog;
    if (a < 0x80000000u || a >= GUEST_RAM_END - 0x2c8u || find(a) >= 0) return;   /* OS threads are switched by this file */
    task_switch_poll(c);
    cm_init(); os_mutex_lock(&g_cm);
    Coro* self = coro_of(c);
    if (!self) { os_mutex_unlock(&g_cm); fprintf(stderr, "[fiber] too many fibers\n"); return; }
    u32 pc = LD32(a + 0x198);
    if (self->gctx == a) {   /* loading its own saved context: a jump back to the save point */
        ctx_from_guest(c, a); self->resume = pc; os_mutex_unlock(&g_cm); return;
    }
    Coro* next = 0;
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && &g_coro[i] != self && g_coro[i].gctx == a && g_coro[i].ctx) { next = &g_coro[i]; break; }
    if (next) { *next->ctx = *c; next->ctx->rsn = 0; ctx_from_guest(next->ctx, a); next->resume = pc; next->go = 1; }
    else if (!self->gctx) {   /* no fiber pattern here (the caller saved no context of its own): exception-return style use, left alone */
        os_mutex_unlock(&g_cm); return;
    }
    else {
        next = coro_slot();
        if (!next) { os_mutex_unlock(&g_cm); fprintf(stderr, "[fiber] too many fibers\n"); return; }
        next->ctx = (Ctx*)calloc(1, sizeof(Ctx)); *next->ctx = *c; next->ctx->rsn = 0; ctx_from_guest(next->ctx, a);
        next->key = 0xffffffffu; next->target = pc; next->go = 1;
        if (nlog++ < 16) fprintf(stderr, "[fiber] new fiber: context %08x, stack %08x, starts at %08x\n", a, next->ctx->r[1], pc);
        os_thread_start(&next->th, fiber_main, next);
    }
    os_cond_broadcast(&g_ccv);
    while (!self->go) os_cond_wait(&g_ccv, &g_cm);
    self->go = 0;
    os_mutex_unlock(&g_cm);
}
/* after an OSLoadContext call in translated code: the save point (OSSaveContext return address) this fiber was
 * resumed at, or 0 when the call returned normally */
/* T99z46 gc2pc_jmptask (runtime/rt.c rt_longjmp_sp): a longjmp to another guest stack.  The task owning that stack
 * continues at the setjmp that filled the buffer (still alive on its own host thread), or starts at the buffer's address
 * if it is new (Mario Party 5's process system makes a new process by writing a stack and an entry into a jump buffer). */
int rt_jmp_resume(Ctx* c, u32 buf);
void rt_jmp_task(Ctx* c, u32 sp0, u32 buf) {
    task_switch_poll(c);
    cm_init();
    u32 to = c->r[1], target = c->lr;
    os_mutex_lock(&g_cm);
    Coro* self = 0;
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx == c) { self = &g_coro[i]; break; }
    if (!self) { self = coro_slot(); if (!self) { os_mutex_unlock(&g_cm); fprintf(stderr, "[task] too many tasks\n"); rt_longjmp(c, buf); return; } self->ctx = c; }
    self->key = sp0;
    Coro* next = coro_find(to, self);
    { static int tr = -1; static unsigned nt; if (tr < 0) tr = hle_trace_on() != 0; if (tr && nt++ < 200) fprintf(stderr, "[task] longjmp %d -> %d: stack %08x -> %08x, continue at %08x\n", (int)(self - g_coro), next ? (int)(next - g_coro) : -1, sp0, to, target); }
    if (next) { *next->ctx = *c; next->ctx->rsn = 0; next->target = target; next->jb = buf; next->go = 1; }
    else {
        static unsigned nlog;
        next = coro_slot();
        if (!next) { os_mutex_unlock(&g_cm); fprintf(stderr, "[task] too many tasks\n"); rt_longjmp(c, buf); return; }
        next->ctx = (Ctx*)calloc(1, sizeof(Ctx)); *next->ctx = *c; next->ctx->rsn = 0; next->key = to; next->target = target; next->jb = 0; next->go = 1;
        if (nlog++ < 16) fprintf(stderr, "[task] new task (longjmp): stack %08x, starts at %08x\n", to, target);
        os_thread_start(&next->th, coro_main, next);
    }
    os_cond_broadcast(&g_ccv);
    while (!self->go) os_cond_wait(&g_ccv, &g_cm);
    self->go = 0;
    u32 jb = self->jb, tgt = self->target; self->jb = 0;
    os_mutex_unlock(&g_cm);
    /* resumed: *c holds the registers the other task left (this task's stack, r3 = the longjmp value) */
    if (jb) rt_jmp_resume(c, jb);   /* back into the live setjmp on this host thread (does not return) */
    if (rt_is_func(tgt)) {   /* a new task given this stack */
        if (self->hasbase) longjmp(self->base, 1);
        rt_call(c, tgt); return;
    }
    { static unsigned n; if (n++ < 8) fprintf(stderr, "[task] T99z46: resumed at %08x with no setjmp alive for it; returning\n", tgt); }
}
u32 rt_ctx_resume(Ctx* c) {
    u32 pc = 0; cm_init(); os_mutex_lock(&g_cm);
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx == c) { pc = g_coro[i].resume; g_coro[i].resume = 0; break; }
    os_mutex_unlock(&g_cm);
    return pc;
}
static void coro_dump(FILE* f) {
    for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used == 1 && g_coro[i].ctx) {
        fprintf(f, "  game task %d (stack near %08x, %s):\n", i, g_coro[i].key, g_coro[i].go ? "resuming" : "parked or running");
        rt_guest_backtrace(f, g_coro[i].ctx, "    ");
    }
}

/* live graph view (platform_aurora.cpp): a JSON array of the guest threads - state and where each one is.  Read from
 * another host thread while the game runs: values may be a moment stale, which is fine for a viewer. */
const char* rt_describe(u32 a, char* buf, size_t n);
int hle_live_threads(char* out, int cap) {
    static const char* st[] = {"free", "suspended", "ready", "dead", "sleeping"};
    int k = snprintf(out, cap, "[");
    for (int i = 0; i < g_nt && i < MAXT && k < cap - 160; i++) {
        if (g_t[i].state == 3 || g_t[i].state == 0) continue;
        char b[96]; const char* where = rt_describe(g_t[i].ctx.lr, b, sizeof b);
        char esc[96]; int j = 0; for (const char* p = where; *p && j < 90; p++) if (*p != '"' && *p != '\\') esc[j++] = *p; esc[j] = 0;
        k += snprintf(out + k, cap - k, "%s{\"i\":%d,\"state\":\"%s\",\"running\":%d,\"at\":\"%s\"}", k > 1 ? "," : "", i,
                      g_t[i].state >= 0 && g_t[i].state <= 4 ? st[g_t[i].state] : "?", i == g_cur, esc);
    }
    k += snprintf(out + k, cap - k, "]");
    return k;
}

/* T99z17 gc2pc_programs: a program switch ends every guest thread of the old program and empties the scheduler, the alarms and the
 * callback queue, as a console reset does.  Guest threads are host threads: each one waiting for the CPU is woken with its kill
 * flag and ends its host thread; the switch waits (up to 2 s) until they have, so no old thread touches the new program's slots.
 * Game task stacks (coroutines) are parked for good: their slots are never handed out again. */
static int g_psw_reset_n;
void hle_thread_exit_to_main(void) {   /* the calling (non-main) thread hands the CPU to the main thread and ends */
    int me = g_cur;
    os_mutex_lock(&g_m); g_t[me].gone = 1; g_t[me].state = 3; g_baton = 0; g_cur = 0; CUR_CHANGED(0); os_cond_broadcast(&g_cv); os_mutex_unlock(&g_m);
    os_thread_exit();
}
void hle_thread_prog_reset(void) {
    int waiting = 0;
    if (g_inited) {
        os_mutex_lock(&g_m);
        for (int i = 1; i < g_nt; i++) if (g_t[i].has_host && !g_t[i].gone) { g_t[i].kill = 1; waiting++; }
        os_cond_broadcast(&g_cv); os_mutex_unlock(&g_m);
        for (int ms = 0; waiting && ms < 2000; ms++) {
            int left = 0; os_mutex_lock(&g_m); for (int i = 1; i < g_nt; i++) if (g_t[i].kill && !g_t[i].gone) left++; os_mutex_unlock(&g_m);
            if (!left) break;
#ifdef _WIN32
            Sleep(1);
#else
            usleep(1000);
#endif
            if (ms == 1999) fprintf(stderr, "[prog] T99z17: %d old thread(s) did not end in 2 s\n", left);
        }
    }
    cm_init(); os_mutex_lock(&g_cm); for (int i = 0; i < MAXCORO; i++) if (g_coro[i].used) g_coro[i].used = 2; os_mutex_unlock(&g_cm);
    memset(g_t, 0, sizeof g_t); g_nt = 0; g_cur = 0; g_inited = 0; g_baton = 0; g_in_irq = 0; memset(g_wait_ep, 0, sizeof g_wait_ep);
    g_swcb = 0; g_swcb_def = 0; g_swcb_busy = 0; g_present_turn = -1; g_lend_dirty = 0; g_quiet_switch = 0; g_sched_off = 0;
    g_grace_end = 0; g_grace_thr = -1;
    memset(g_al, 0, sizeof g_al); g_qn = 0; g_qh = 0; g_defn = 0;
    g_queue_card = 0; g_queue_arq = 0; g_queue_dvd = 0; memset(&g_queue_rd, 0, sizeof g_queue_rd);
    fprintf(stderr, "[prog] T99z17: %d guest thread(s) of the old program ended; scheduler, alarms and queued callbacks emptied (switch %d)\n", waiting, ++g_psw_reset_n);
}
