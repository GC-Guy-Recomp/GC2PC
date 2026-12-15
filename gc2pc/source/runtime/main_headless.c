/* Headless boot test: runs the recompiled game entry with no display. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
extern Ctx* g_main_ctx;
void hle_dump_guest_threads(FILE*);
static void on_term(int s) { fprintf(stderr, "\n*** stopped (signal %d); guest threads:\n", s); hle_dump_guest_threads(stderr); fflush(stderr); _exit(124); }
int rt_load_image(const char*, u32*);
int rt_mem_init(void);
void hle_init_lowmem(Ctx*);
void dvdfs_set_root(const char*);
int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s image.bin\n", argv[0]); return 1; }
    if (!rt_mem_init()) return 1;
    u32 entry; if (!rt_load_image(argv[1], &entry)) return 1;
    static Ctx ctx; Ctx* c = &ctx; g_main_ctx = c;
    signal(SIGTERM, on_term); signal(SIGABRT, on_term);
    if (getenv("TTYD_ROOT")) dvdfs_set_root(getenv("TTYD_ROOT"));
    hle_init_lowmem(c);
    if (getenv("TTYD_TRACE")) fprintf(stderr, "sdata table @804151b8: %08x %08x\n", LD32(0x804151b8), LD32(0x804151bc));
    { void rt_fp_init(void); rt_fp_init(); }   /* T99z46 gc2pc_fprf */
    fprintf(stderr, "entering guest at 0x%08x\n", entry);
    { void rt_run(Ctx*, u32); rt_run(c, entry); }   /* T99z17 */
    fprintf(stderr, "guest returned\n");
    return 0;
}
