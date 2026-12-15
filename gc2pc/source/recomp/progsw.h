/* T99z17 gc2pc_programs: one record per program of the exe (program switch).  Program 0 is the disc's own program; programs
 * 1..n are the ones the disc starts besides it (tools/programs.py: a .tgc's inner disc, ...).  Each program's generated files
 * define the same set of tables and values (func_table.c, modules.c); in program k they carry the prefix p<k>_.  prog_desc.c
 * (generated) fills a GcProgram with that program's ones, programs.c (generated, program 0's folder) lists them all, and the
 * runtime reads them through g_cur_prog.  Tables are kept as untyped pointers here: the runtime file that reads one has its type. */
#ifndef GC2PC_PROGSW_H
#define GC2PC_PROGSW_H
#include "rt.h"
typedef struct GcProgram {
    int k; const char* name; const char* image; u32 entry; u32 dol_off; const char* game_dir;
    const void* func_table; const u32* func_table_n;
    const void* fname_table; const u32* fname_table_n;
    const void* a2m_desc; const void* a2m_disc; const u32* a2m_disc_n; const u32* a2m_n; const void* a2m_sig;
    const void* ovl_desc; const u32* ovl_n; const void* ovl_sig; const u32* ovl_slot; const u32* ovl_slot_n;
    unsigned* live_hits; volatile unsigned* live_last; const unsigned* live_n; const char* const* live_names;
    u32* arena_lo_init; const int* arena_sda_hi; const int* arena_sda_lo; const int* arena_sda_ok; const u32* arq_defer_cb;
    const int* currheap_sda; const int* currheap_sda_ok; u32* dol_bss_end; u32* game_DVDFSInit; const char* game_id;
    const u32* hwbase_init; const int* legacy_sched; const u32* rel_hi; const u32* rel_lo; u32* stack_addr_init; u32* stack_end_init;
    const int* vi_retrace_sda; const int* vi_retrace_sda_ok;
    const void* (*find_module)(u32); const void* (*module_at)(int); int (*module_count)(void);
    int (*module_data_range)(u32, u32*, u32*); int (*module_data_range_i)(int, u32*, u32*);
    void (*reset_module)(u32); void (*reset_module_i)(int);
} GcProgram;

/* declarations of one program's symbols (p: its prefix, empty for program 0) - only for prog_desc.c */
#define PROGSW_DECLARE(p) \
    extern const char p##g_func_table[]; extern const u32 p##g_func_table_n; extern const char p##g_fname_table[]; extern const u32 p##g_fname_table_n; \
    extern const char p##g_a2m_desc[]; extern const char p##g_a2m_disc[]; extern const u32 p##g_a2m_disc_n; extern const u32 p##g_a2m_n; extern const char p##g_a2m_sig[]; \
    extern const char p##g_ovl_desc[]; extern const u32 p##g_ovl_n; extern const char p##g_ovl_sig[]; extern const u32 p##g_ovl_slot[]; extern const u32 p##g_ovl_slot_n; \
    extern unsigned p##g_live_hits[]; extern volatile unsigned p##g_live_last; extern const unsigned p##g_live_n; extern const char* const p##g_live_names[]; \
    extern u32 p##g_arena_lo_init; extern const int p##g_arena_sda_hi, p##g_arena_sda_lo, p##g_arena_sda_ok; extern const u32 p##g_arq_defer_cb; \
    extern const int p##g_currheap_sda, p##g_currheap_sda_ok; extern u32 p##g_dol_bss_end; extern u32 p##g_game_DVDFSInit; extern const char p##g_game_id[8]; \
    extern const u32 p##g_hwbase_init[]; extern const int p##g_legacy_sched; extern const u32 p##g_rel_hi, p##g_rel_lo; extern u32 p##g_stack_addr_init, p##g_stack_end_init; \
    extern const int p##g_vi_retrace_sda, p##g_vi_retrace_sda_ok; \
    const void* p##rt_find_module(u32); const void* p##rt_module_at(int); int p##rt_module_count(void); \
    int p##rt_module_data_range(u32, u32*, u32*); int p##rt_module_data_range_i(int, u32*, u32*); void p##rt_reset_module(u32); void p##rt_reset_module_i(int);

#define PROGSW_RECORD(p, kk, nm, img, ent, dol, dir) { kk, nm, img, ent, dol, dir, \
    p##g_func_table, &p##g_func_table_n, p##g_fname_table, &p##g_fname_table_n, \
    p##g_a2m_desc, p##g_a2m_disc, &p##g_a2m_disc_n, &p##g_a2m_n, p##g_a2m_sig, \
    p##g_ovl_desc, &p##g_ovl_n, p##g_ovl_sig, p##g_ovl_slot, &p##g_ovl_slot_n, \
    p##g_live_hits, &p##g_live_last, &p##g_live_n, p##g_live_names, \
    &p##g_arena_lo_init, &p##g_arena_sda_hi, &p##g_arena_sda_lo, &p##g_arena_sda_ok, &p##g_arq_defer_cb, \
    &p##g_currheap_sda, &p##g_currheap_sda_ok, &p##g_dol_bss_end, &p##g_game_DVDFSInit, p##g_game_id, \
    p##g_hwbase_init, &p##g_legacy_sched, &p##g_rel_hi, &p##g_rel_lo, &p##g_stack_addr_init, &p##g_stack_end_init, \
    &p##g_vi_retrace_sda, &p##g_vi_retrace_sda_ok, \
    p##rt_find_module, p##rt_module_at, p##rt_module_count, p##rt_module_data_range, p##rt_module_data_range_i, \
    p##rt_reset_module, p##rt_reset_module_i }

#ifdef __cplusplus
extern "C" {
#endif
extern const GcProgram* const g_programs[];
extern const int g_programs_n;
extern const GcProgram* g_cur_prog;   /* runtime/rt.c */
#ifdef __cplusplus
}
#endif
#endif
