/* Memory card emulation backed by host files.
 * Each card file is stored as a standard Dolphin .gci (0x40-byte directory entry + data blocks) in the
 * "saves" folder, so saves can be exchanged with Dolphin. Channel A only. Async calls complete on the next
 * event poll (callbacks run from hle_poll_events, like the SDK's EXI-interrupt callbacks). */
#include "hle.h"
#include "progsw_rt.h"   /* T99z17: per-program tables and values through the current program */
#include <time.h>
#include <ctype.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define MKDIR(p) _mkdir(p)
#else
#include <dirent.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

enum { R_READY = 0, R_BUSY = -1, R_NOCARD = -3, R_NOFILE = -4, R_EXIST = -7, R_NOENT = -8, R_INSSPACE = -9, R_NAMETOOLONG = -12, R_FATAL = -128 };
#define SECTOR 8192
#define CARD_MBIT 128         /* 128 Mbit = 2043 blocks, the largest official card (Memory Card 2043).  A 251-block card is too small for games that
                               * want room for every kind of save at once: Madden NFL 08 lists ~500 blocks across its file types and refused to go on
                               * ("INSUFFICIENT SPACE") on 251; 4 Mbit it rejects as too small outright.  A bigger card only ever gives more room. */
#define CARD_BLOCKS 2043
#define MAXFILES 127          /* the directory of a real card holds 127 files */

typedef struct { int used; char name[33]; u8 hdr[0x40]; u8* data; u32 len; char home[600]; } CFile;   /* home: the file it came from (launcher card screen) */
/* T62: two memory card slots.  Each card has its own directory of files and its own result code; every card call picks
 * the card by the channel it names (0 = slot A, 1 = slot B), so slot A behaves exactly as before.  Slot B is the card
 * named by card_b= in the game's .ini (or GC2PC_CARD_B): a Dolphin memory card image (.raw / .gcp) or a folder of .gci
 * saves.  That card is only read: whatever the game writes to slot B is kept in the "saves_slotB" folder (loaded over
 * the card's own files next time), so the Dolphin card file is never changed.  Without card_b slot B is empty, as before. */
typedef struct { CFile f[MAXFILES]; s32 result, pend_res; int pend_polls; } Card;
static Card g_card[2];   /* zeroed: result R_READY (0), no files */
static int g_cc;   /* the card the current call is about */
#define g_f (g_card[g_cc].f)
#define g_result (g_card[g_cc].result)
#define g_pend_res (g_card[g_cc].pend_res)
#define g_pend_polls (g_card[g_cc].pend_polls)
char g_card_b[1024];            /* set from the .ini (platform_aurora.cpp) */
/* T99z99 gc2pc_cardslots (GC2PC_NO_CARDSLOTS=1: off): memory cards "in the console".  gc2pc\memorycards.ini names the card in each
 * slot for every converted game and the GameCube Menu: slot_a= (empty: slot A is the game's own saves folder, as before) and
 * slot_b= (a game's own card_b= still wins for that game; the GameCube Menu passes its slot B in through hle_card_insert_b).
 * Paths are relative to the gc2pc folder or absolute.  A card made by gc2pc ("Create a memory card": gc2pc\MemoryCards\ *.raw,
 * a Dolphin-format 2043-block card image) is written to directly by the games; any other card image keeps the old rule (a game
 * never changes it: what the game writes to slot B stays in saves_slotB).  A card in slot A is always written to (a copy
 * <card>.before-gc2pc is made once of a card gc2pc did not make).  A missing card file: the slot works as before. */
static char g_card_a[1024], g_card_bg[1024]; static int g_slots_read;
static int cs_on(void) { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_CARDSLOTS") == NULL; return v; }
static void cs_root(char* out, size_t n) {   /* the gc2pc folder: here (the GameCube Menu) or two up (Ports\<game>) */
    struct stat st;
    if (stat("GameCube_Menu_tools.ps1", &st) == 0) snprintf(out, n, ".");
    else if (stat("../../GameCube_Menu_tools.ps1", &st) == 0) snprintf(out, n, "../..");
    else snprintf(out, n, ".");
}
static void cs_resolve(const char* v, char* out, size_t n) {
    char root[16]; cs_root(root, sizeof root);
    if (!v || !v[0]) { out[0] = 0; return; }
    if (v[0] == '/' || v[0] == '\\' || (v[0] && v[1] == ':')) snprintf(out, n, "%s", v); else snprintf(out, n, "%s/%s", root, v);
}
void hle_card_read_slots(void) {
    g_slots_read = 1; g_card_a[0] = g_card_bg[0] = 0;
    const char* ea = getenv("GC2PC_CARD_A"); if (ea && *ea) snprintf(g_card_a, sizeof g_card_a, "%s", ea);
    if (!cs_on()) return;
    char root[16], p[64]; cs_root(root, sizeof root); snprintf(p, sizeof p, "%s/memorycards.ini", root);
    FILE* f = fopen(p, "rb"); if (!f) return;
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        size_t l = strlen(line); while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = 0;
        if (!strncmp(line, "slot_a=", 7) && !g_card_a[0]) cs_resolve(line + 7, g_card_a, sizeof g_card_a);
        else if (!strncmp(line, "slot_b=", 7)) cs_resolve(line + 7, g_card_bg, sizeof g_card_bg);
    }
    fclose(f);
    if (g_card_a[0]) fprintf(stderr, "[card] T99z99 gc2pc_cardslots: slot A: %s\n", g_card_a);
    if (g_card_bg[0]) fprintf(stderr, "[card] T99z99 gc2pc_cardslots: slot B (every game): %s\n", g_card_bg);
}
static int cm_on(void);
static const char* card_a_src(void) { if (!g_slots_read) hle_card_read_slots(); return g_card_a; }
static const char* card_b_src(void) {
    const char* e = getenv("GC2PC_CARD_B"); if (e && *e) return e;
    if (g_card_b[0] || cm_on()) return g_card_b;   /* the game's own slot B card; the GameCube Menu's slot B (hle_card_insert_b) */
    if (!g_slots_read) hle_card_read_slots();
    return g_card_bg;
}
static int slot_b(void) { return card_b_src()[0] != 0; }
static int is_file(const char* p) { struct stat st; return p && p[0] && stat(p, &st) == 0 && !(st.st_mode & S_IFDIR); }
/* a card gc2pc made (a "MemoryCards" folder): the games write to it */
static int made_card(const char* p) {
    const char* k = "memorycards"; for (const char* q = p; q && *q; q++) { size_t i = 0; while (k[i] && q[i] && tolower((unsigned char)q[i]) == k[i]) i++;
        if (!k[i] && (q == p || q[-1] == '/' || q[-1] == '\\') && (q[i] == '/' || q[i] == '\\')) return 1; }
    return 0;
}
static int slot_a_img(void) {
    const char* a = card_a_src(); if (!a[0]) return 0;
    if (is_file(a)) return 1;
    static int said; if (!said++) fprintf(stderr, "[card] T99z99: the card in slot A (%s) is missing: slot A is the game's saves folder\n", a);
    return 0;
}
static const char* img_path(int cc) { return cc ? card_b_src() : card_a_src(); }
/* the card in slot cc is an image that this program writes to */
static int img_rw(int cc) { if (cc == 0) return slot_a_img(); return slot_b() && is_file(card_b_src()) && (cm_on() || made_card(card_b_src())); }
static u32 g_foreign_blk[2], g_foreign_files[2];   /* other games' saves on a card image a game writes to (kept as they are) */
static void img_write(void);
/* select the card for a channel; 0 when there is no card in that slot */
static int sel(s32 chan) { if (chan == 0) { g_cc = 0; return 1; } if (chan == 1 && slot_b()) { g_cc = 1; return 1; } return 0; }
static struct { u32 base, stride, flag, r13; int ok; } g_cm;   /* __CARDBlock, its size, the library's "initialised" word */
static void cm_attach(u32 chan, u32 work, u32 r13);   /* T99z58 (end of this file) */
static void apply_dirent(int i, const u8* e); static void cm_home_for(const u8* hdr, const char* name, char* out, size_t n); void cm_new_home(CFile* f);
static u32 g_img_blocks[2];   /* T99z58: the launcher's card screen: a card image's own size in blocks (0 = the 2043-block card) */
static int cm_on(void);
static int img_size_on(void) { return (cm_on() || img_rw(g_cc)) && g_img_blocks[g_cc] > 5; }   /* T99z99: a card image's own size */
static u32 user_blocks(void) { return img_size_on() ? g_img_blocks[g_cc] - 5 - (cm_on() ? 0 : g_foreign_blk[g_cc]) : CARD_BLOCKS; }
static u32 card_mbit(void) { return img_size_on() ? g_img_blocks[g_cc] / 16 : CARD_MBIT; }
static void pw_flush(void);
void hle_card_flush(void);
static int g_fast = 0;
char g_save_dir[512] = "saves";
static const char* cdir(void) { return g_cc ? "saves_slotB" : g_save_dir; }
void hle_queue_callback(u32 fn, u32 a0, u32 a1);
void hle_queue_card_callback(u32 fn, u32 chan, u32 result);

static void hostpath(const char* name, char* out, size_t n) {
    char safe[40]; int j = 0;
    for (int i = 0; name[i] && j < 38; i++) { char ch = name[i]; safe[j++] = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-' || ch == '.') ? ch : '_'; }
    safe[j] = 0; snprintf(out, n, "%s/%s.gci", cdir(), safe);
}
static u32 be32(const u8* p) { return ((u32)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static void put32(u8* p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put16(u8* p, u32 v) { p[0] = v >> 8; p[1] = v; }

/* The file time the card directory records: the console clock (OSGetTime) in seconds, as the SDK's CARDWrite sets it.
 * Games compare it with the time they store inside the save (Dragon Ball Z Budokai 2 called a save written with the
 * host's wall clock corrupt: the two differ by the seconds the game clock lags behind). */
u32 rt_mftb_hi(void); u32 rt_mftb_lo(void);
static u32 card_now(void) { u64 tb = ((u64)rt_mftb_hi() << 32) | rt_mftb_lo(); return (u32)(tb / 40500000ull); }
static int cm_on(void);
static void cm_changed(void);
static void file_path(const CFile* f, char* out, size_t n) { if (f->home[0]) snprintf(out, n, "%s", f->home); else hostpath(f->name, out, n); }
static void persist(CFile* f) {
    if (img_rw(g_cc) && !f->home[0]) { if (cm_on()) cm_changed(); else img_write(); return; }   /* a card image: written whole (T99z99: slot A and gc2pc's cards too) */
    if (!f->home[0]) MKDIR(cdir());
    char path[700]; file_path(f, path, sizeof path);
    FILE* fp = fopen(path, "wb"); if (!fp) { fprintf(stderr, "card: cannot write %s\n", path); return; }
    put16(f->hdr + 0x38, f->len / SECTOR);
    fwrite(f->hdr, 1, 0x40, fp); fwrite(f->data, 1, f->len, fp); fclose(fp);
    if (cm_on()) cm_changed();
}
static u8 g_cm_id[2][6]; static int g_cm_have_id[2];   /* T99z58: the game a card-screen request is about (__CARDSetDiskID) */
static CFile* find(const char* name) {
    if (cm_on() && g_cm_have_id[g_cc]) { for (int i = 0; i < MAXFILES; i++) if (g_f[i].used && !strncmp(g_f[i].name, name, 32) && !memcmp(g_f[i].hdr, g_cm_id[g_cc], 6)) return &g_f[i]; }
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used && !strncmp(g_f[i].name, name, 32)) return &g_f[i];
    if (img_rw(g_cc)) return NULL;   /* T99z99: a card image holds all its files (loaded at mount) */
    char path[700]; hostpath(name, path, sizeof path);
    FILE* fp = fopen(path, "rb"); if (!fp) return NULL;
    CFile* slot = NULL; for (int i = 0; i < MAXFILES; i++) if (!g_f[i].used) { slot = &g_f[i]; break; }
    if (!slot) { fclose(fp); return NULL; }
    memset(slot, 0, sizeof *slot);
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
    if (sz < 0x40 || fread(slot->hdr, 1, 0x40, fp) != 0x40) { fclose(fp); return NULL; }
    slot->len = (u32)(sz - 0x40); slot->data = (u8*)calloc(1, slot->len ? slot->len : 1);
    if (fread(slot->data, 1, slot->len, fp) != slot->len) { /* truncated file: keep what we have */ }
    fclose(fp); slot->used = 1;
    if (slot->hdr[7] == 0xff && slot->hdr[0x30] == 0xff && slot->hdr[0x31] == 0xff) { slot->hdr[7] = 0; put16(slot->hdr + 0x30, 0); put16(slot->hdr + 0x32, 0); }   /* saves made by older builds */ snprintf(slot->name, sizeof slot->name, "%.32s", (char*)slot->hdr + 8);
    return slot;
}
/* T60: the game code + maker a save belongs to come from the disc header the host read (sys/boot.bin), not from guest
 * memory at 0x80000000: in SpongeBob BfBB that memory no longer held "GQPE78" when the game created its save, the new
 * file got a blank game code, and the game's own check of the code called the card damaged and deleted the file. */
extern u8 g_disc_header[0x440]; extern int g_have_disc_header;
static const u8* card_gameid(void) { return g_have_disc_header ? (const u8*)g_disc_header : (const u8*)g_game_id; }
static int card_trace(void) { static int t = -1; if (t < 0) t = hle_trace_on() != NULL; return t; }
#define CTRACE(...) do { if (card_trace()) { fprintf(stderr, "[card] " __VA_ARGS__); fputc('\n', stderr); } } while (0)
static int fileno_of(CFile* f) { return (int)(f - g_f); }
/* An asynchronous request without a callback is polled with CARDGetResultCode; on the console it reports BUSY for a
 * while before the result.  Games that drive a save as a series of requests from that poll (Dragon Ball Z Budokai 2:
 * write copy B, write copy A, set the icon/comment) never started the later steps when the very first poll already
 * said READY, so their saves had one copy and no icon/comment and were "corrupt" after a restart. */
static void complete(u32 cb, s32 res) { CTRACE("  -> result %d (callback %08x)", (int)res, cb); if (!cb || !rt_is_func(cb)) { g_result = R_BUSY; g_pend_res = res; g_pend_polls = 2; return; } g_result = R_BUSY; hle_queue_card_callback(cb, (u32)g_cc, (u32)res); }   /* callback(chan, result) */

/* A request that fails at once (file exists, no such file, no space...) also becomes the card's current result on the
 * console: the SDK's __CARDPutControlBlock(card, result) stores it, and CARDGetResultCode then reports it.  Without this
 * a game that polls the result after such a call saw the previous success - Sonic Heroes "created" a save that already
 * existed, was told it worked, and wrote its new-game data over the player's save. */
static s32 cres(s32 r) { g_result = r; g_pend_polls = 0; return r; }
/* A call that succeeds leaves READY as the card's result too (the SDK ends every public call with
 * __CARDPutControlBlock(card, CARD_RESULT_READY)).  Without it a failed call earlier (SpongeBob's CARDOpen probes for save
 * slots that do not exist -> -4) stayed the card's result: the game's next CARDGetResultCode saw NOFILE after a perfectly
 * good CARDGetStatus and called its first save "damaged".  A request still in flight keeps its BUSY. */
static s32 cok(void) { if (g_result != R_BUSY) { g_result = R_READY; g_pend_polls = 0; } return R_READY; }
int g_card_hle = 0;   /* the game's card library is the host one (runtime/hle/card.c) */
HLE(CARDInit) { g_card_hle = 1; if (!g_slots_read) hle_card_read_slots();   /* T99z99: which cards are in the slots (logged) */ CTRACE("CARDInit(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);}
static int g_b_gap, g_a_gap;   /* T99z58: polls for which slot B (T99z99: or A) reads empty after the launcher swapped its card (the program sees it taken out) */
HLE(CARDProbe) { CTRACE("CARDProbe(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (ARG(0) == 1 && g_b_gap > 0) { g_b_gap--; RET(0); return; } if (ARG(0) == 0 && g_a_gap > 0) { g_a_gap--; RET(0); return; } RET(ARG(0) == 0 || (ARG(0) == 1 && slot_b())); }
HLE(CARDProbeEx) { CTRACE("CARDProbeEx(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* s32 CARDProbeEx(chan, s32* memSize, s32* sectorSize) */
    if (!sel(SARG(0))) { RET(R_NOCARD); return; }
    if (ARG(1)) ST32(ARG(1), CARD_MBIT); if (ARG(2)) ST32(ARG(2), SECTOR); RET(R_READY);
}
HLE(CARDSetFastMode) { CTRACE("CARDSetFastMode(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); RET(g_fast); g_fast = ARG(0) != 0; }
void hle_spin_poll(Ctx* c);
HLE(CARDGetResultCode) { hle_spin_poll(c); pw_flush();   /* gc2pc_spinpoll */ s32 r = R_NOCARD; if (sel(SARG(0))) { if (g_result == R_BUSY && g_pend_polls > 0 && --g_pend_polls == 0) g_result = g_pend_res; r = g_result; } { static unsigned nt; if (nt++ < 600) CTRACE("CARDGetResultCode(%x) -> %d lr=%08x", ARG(0), (int)r, c->lr); } RET((u32)r); }
/* every .gci in the saves folder that belongs to this game (same game code + maker) is on the card */
static void load_slot_b(void);
static void cm_load_a(void);
static void load_slot_a_img(void);
static void load_all(void) {
    if (g_cc == 1) { load_slot_b(); return; }
    if (cm_on()) { cm_load_a(); return; }
    if (slot_a_img()) { load_slot_a_img(); return; }   /* T99z99 */
    char names[MAXFILES][64]; int n = 0;
#ifdef _WIN32
    char pat[600]; snprintf(pat, sizeof pat, "%s/*.gci", g_save_dir); struct _finddata_t fd; intptr_t h = _findfirst(pat, &fd);
    if (h != -1) { do { if (n < MAXFILES) snprintf(names[n++], 64, "%s", fd.name); } while (_findnext(h, &fd) == 0); _findclose(h); }
#else
    DIR* d = opendir(g_save_dir); struct dirent* e;
    if (d) { while ((e = readdir(d))) { size_t l = strlen(e->d_name); if (l > 4 && !strcmp(e->d_name + l - 4, ".gci") && n < MAXFILES) snprintf(names[n++], 64, "%s", e->d_name); } closedir(d); }
#endif
    for (int i = 0; i < n; i++) {
        char path[700]; snprintf(path, sizeof path, "%s/%s", g_save_dir, names[i]);
        FILE* fp = fopen(path, "rb"); if (!fp) continue; u8 h[0x40]; size_t got = fread(h, 1, 0x40, fp); fclose(fp);
        if (got != 0x40 || memcmp(h, card_gameid(), 4) || memcmp(h + 4, card_gameid() + 4, 2)) continue;
        char nm[33]; snprintf(nm, sizeof nm, "%.32s", (char*)h + 8); (void)find(nm);
    }
}
HLE(CARDMountAsync) { pw_flush(); CTRACE("CARDMountAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, workArea, detachCb, attachCb */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    load_all();   /* existing saves from the host, so CARDGetStatus / CARDFastOpen by file number see them */
    if (cm_on()) cm_attach((u32)SARG(0), ARG(1), c->r[13]);   /* T99z58: the launcher's card screen */
    g_result = R_BUSY; if (ARG(3)) hle_queue_card_callback(ARG(3), (u32)g_cc, R_READY); else g_result = R_READY;
    RET(R_READY);
}
HLE(CARDUnmount) { pw_flush(); CTRACE("CARDUnmount(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } g_result = R_READY;
    if (cm_on() && g_cm.ok > 0 && SARG(0) >= 0 && SARG(0) <= 1) ST32(g_cm.base + (u32)SARG(0) * g_cm.stride, 0);   /* T99z58: the library sees the card detached */
    RET(R_READY); }
HLE(CARDCheckAsync) { CTRACE("CARDCheckAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* CARDCheckAsync(chan, cb) or, when the signature matched the Ex variant, CARDCheckExAsync(chan, s32* xferBytes, cb) */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    if (ARG(1) && !rt_is_func(ARG(1)) && (!ARG(2) || rt_is_func(ARG(2)))) { ST32(ARG(1), 0); complete(ARG(2), R_READY); }
    else complete(ARG(1), R_READY);
    RET(R_READY);
}
/* Formatting never deletes the player's saves: they are renamed to <name>.gci.formatted-<time> (a function wrongly named
 * CARDFormatAsync in game code once wiped a save folder).  Slot B (a Dolphin card) is never formatted: its files are only dropped from this session. */
HLE(CARDFormatAsync) { CTRACE("CARDFormatAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    if (img_rw(g_cc) && !cm_on()) {   /* T99z99: a card image: this game's saves go (other games' saves on it stay) */
        fprintf(stderr, "[card] the game formatted the memory card in slot %c: its own saves on the card were removed\n", g_cc ? 'B' : 'A');
        for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
        img_write(); complete(ARG(1), R_READY); RET(R_READY); return;
    }
    fprintf(stderr, "[card] the game formatted the memory card: saves kept as *.gci.formatted-*\n");
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { char p[700], q[760]; file_path(&g_f[i], p, sizeof p); snprintf(q, sizeof q, "%s.formatted-%ld", p, (long)time(NULL)); rename(p, q); free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    complete(ARG(1), R_READY); RET(R_READY);
}
HLE(CARDFreeBlocks) { CTRACE("CARDFreeBlocks(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, u32* byteNotUsed, u32* filesNotUsed */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    int used = 0, nf = 0; for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { used += g_f[i].len / SECTOR; nf++; }
    if (ARG(1)) ST32(ARG(1), (user_blocks() - used) * SECTOR); if (ARG(2)) ST32(ARG(2), 127 - nf - (img_size_on() && !cm_on() ? (int)g_foreign_files[g_cc] : 0));
    RET(cok());
}
HLE(CARDGetSerialNo) { CTRACE("CARDGetSerialNo(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } if (ARG(1)) { ST32(ARG(1), 0x00c0ffee); ST32(ARG(1) + 4, 0x13370001); } RET(cok()); }
HLE(CARDCancel) { CTRACE("CARDCancel(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (ARG(0) >= 0x80000000u && ARG(0) < 0x81800000u) sel((s32)LD32(ARG(0))); g_result = R_READY; RET(R_READY); }

static void fill_fileinfo(u32 fi, int chan, int fileno, u32 len) {
    ST32(fi, chan); ST32(fi + 4, fileno); ST32(fi + 8, 0); ST32(fi + 12, len); ST16(fi + 16, 0);
}
/* CARDOpen(chan, path, info) and CARDFastOpen(chan, fileNo, info) share one signature, so the name-based recogniser can label
 * either one with the other's name (Madden NFL 08's FastOpen(0, 0, info) arrived as CARDOpen with a NULL path).  The second
 * argument tells them apart: a guest pointer is a path, a small number is a directory index. */
static int is_fileno(u32 a) { return a < 0x1000; }
/* T99v: as the SDK's CARDOpen / CARDFastOpen do first, the file info's channel becomes -1 until the open succeeds, and a read or
 * write through a file info that is not open answers CARD_RESULT_FATAL_ERROR (-128: __CARDGetControlBlock / __CARDSeek), not
 * "no file" (-4).  LEGO Star Wars II reads its save through a file info whose open had failed (no save on the card): with -4 its
 * card state machine has no case for it and repeats the read every frame - a black screen after the logos; -128 is a case it
 * handles (its error state 0x15).  GC2PC_NO_CARDFATAL=1: the old answers. */
static int cardfatal_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_CARDFATAL") == NULL; return t; }
static void info_unopened(u32 info) { if (cardfatal_on() && info >= 0x80000000u && info < 0x81800000u - 8) ST32(info, 0xffffffffu); }
static s32 fast_open(int chan, int n, u32 info) {
    if (n >= 0 && n < MAXFILES) info_unopened(info);
    if (!sel(chan)) return R_NOCARD;
    if (n < 0 || n >= MAXFILES || !g_f[n].used) return cres(R_NOFILE);
    fill_fileinfo(info, chan, n, g_f[n].len); return cok();
}
HLE(CARDOpen) { pw_flush(); CTRACE("CARDOpen(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, path, CARDFileInfo* */
    if (is_fileno(ARG(1))) { RET((u32)fast_open(SARG(0), (int)ARG(1), ARG(2))); return; }
    info_unopened(ARG(2));
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    CFile* f = find(gstr(ARG(1))); CTRACE("  open \"%s\" -> %s", gstr(ARG(1)), f ? "found" : "no such file"); if (!f) { RET((u32)cres(R_NOFILE)); return; }
    fill_fileinfo(ARG(2), SARG(0), fileno_of(f), f->len); RET(cok());
}
HLE(CARDClose) { pw_flush(); CTRACE("CARDClose(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (ARG(0) >= 0x80000000u && ARG(0) < 0x81800000u) sel((s32)LD32(ARG(0))); RET(cok()); }
HLE(CARDCreateAsync) { CTRACE("CARDCreateAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, path, size, CARDFileInfo*, cb */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    const char* nm = gstr(ARG(1)); u32 size = ARG(2);
    if (strlen(nm) > 32) { RET((u32)cres(R_NAMETOOLONG)); return; }
    if (find(nm)) { RET((u32)cres(R_EXIST)); return; }
    int used = 0; for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) used += g_f[i].len / SECTOR;
    if (size % SECTOR || size == 0 || (int)(size / SECTOR) > (int)user_blocks() - used) { RET((u32)cres(R_INSSPACE)); return; }
    CFile* f = NULL; for (int i = 0; i < MAXFILES; i++) if (!g_f[i].used) { f = &g_f[i]; break; }
    if (f && img_size_on() && !cm_on()) { int nf = 0; for (int i = 0; i < MAXFILES; i++) nf += g_f[i].used; if (nf + (int)g_foreign_files[g_cc] >= MAXFILES) f = NULL; }   /* T99z99 */
    if (!f) { RET((u32)cres(R_INSSPACE)); return; }
    memset(f, 0, sizeof *f); f->used = 1; snprintf(f->name, sizeof f->name, "%s", nm); f->len = size; f->data = (u8*)calloc(1, size);
    memset(f->hdr, 0xff, sizeof f->hdr);
    memcpy(f->hdr, card_gameid(), 4); memcpy(f->hdr + 4, card_gameid() + 4, 2);   /* game code + maker from the boot info */
    if (cm_on() && g_cm_have_id[g_cc]) memcpy(f->hdr, g_cm_id[g_cc], 6);   /* the launcher's card screen: the game the copy is for */
    memset(f->hdr + 8, 0, 32); memcpy(f->hdr + 8, nm, strlen(nm));
    put32(f->hdr + 0x28, card_now()); f->hdr[0x34] = 0x04; f->hdr[0x35] = 0;   /* public */
    f->hdr[7] = 0; put16(f->hdr + 0x30, 0); put16(f->hdr + 0x32, 0);   /* as the SDK's CARDCreate: no banner, no icons (0xff here read as
                                                                   * every icon present, and DBZ2 called its new save corrupt) */
    if (cm_on()) {   /* T99z58: the launcher's card screen: the new file goes where the files of its card are kept */
        void cm_new_home(CFile* f); cm_new_home(f); }
    fill_fileinfo(ARG(3), SARG(0), fileno_of(f), size);
    persist(f); complete(ARG(4), R_READY); RET(R_READY);
}
HLE(CARDDelete) { pw_flush(); CTRACE("CARDDelete(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    /* T99z58 gc2pc_fastdelete: CARDFastDelete(chan, fileNo) has the same shape and can be named CARDDelete (the boot ROM's card
     * screen erases with it); a file number is small, a name is an address.  GC2PC_NO_FASTDELETE=1: names only, as before. */
    static int fdoff = -1; if (fdoff < 0) fdoff = getenv("GC2PC_NO_FASTDELETE") != NULL;
    CFile* f = (!fdoff && ARG(1) < MAXFILES) ? (g_f[ARG(1)].used ? &g_f[ARG(1)] : NULL) : find(gstr(ARG(1))); if (!f) { RET((u32)cres(R_NOFILE)); return; }
    char p[700]; file_path(f, p, sizeof p); if (!(img_rw(g_cc) && !f->home[0])) remove(p); free(f->data); memset(f, 0, sizeof *f); if (cm_on()) cm_changed(); else if (img_rw(g_cc)) img_write(); RET(cok());
}
/* An asynchronous write takes the data when the transfer actually happens, not when it is requested: on the console the
 * DMA runs later, and games finish the buffer after starting the write (Dragon Ball Z Budokai 2 stores its checksum then;
 * copying at the request saved a buffer without it, and the save was "corrupt" when loaded).  The pending write is
 * done when the game next asks about the card (result code, callback, any other card call). */
static struct { int on, n, chan; u32 buf, len, off; } g_pw;
static void pw_flush(void) {
    if (!g_pw.on) return; g_pw.on = 0;
    int keep = g_cc; g_cc = g_pw.chan;   /* the write belongs to the card it was made on */
    CFile* f = (g_pw.n >= 0 && g_pw.n < MAXFILES && g_f[g_pw.n].used) ? &g_f[g_pw.n] : NULL;
    if (f && g_pw.off + g_pw.len <= f->len) { memcpy(f->data + g_pw.off, MP(g_pw.buf), g_pw.len); put32(f->hdr + 0x28, card_now()); persist(f); }
    g_cc = keep;
}
static CFile* by_info(u32 fi) { if (!sel((s32)LD32(fi))) return NULL; int n = (int)LD32(fi + 4); return (n >= 0 && n < MAXFILES && g_f[n].used) ? &g_f[n] : NULL; }
/* T99t: a read of a file that is not open (LEGO Star Wars II reads its save every frame after a scan that found nothing, and the
 * picture stays black): the result, the file-info contents and the guest call stack, the first 2 times */
void rt_guest_backtrace(FILE* f, const Ctx* c, const char* indent);
static void card_bad_read(Ctx* c, const char* fn, u32 fi) {
    static unsigned n; if (n++ >= 2) return;
    fprintf(stderr, "[card] T99t: %s on a file that is not open (file info %08x: chan %d, file %d) -> %d; the game's call stack:\n", fn, fi,
            fi >= 0x80000000u && fi < 0x81800000u ? (int)LD32(fi) : -1, fi >= 0x80000000u && fi < 0x81800000u ? (int)LD32(fi + 4) : -1, cardfatal_on() ? R_FATAL : R_NOFILE);
    rt_guest_backtrace(stderr, c, "    ");
}
HLE(CARDReadAsync) { pw_flush(); CTRACE("CARDReadAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* CARDFileInfo*, buf, length, offset, cb */
    CFile* f = by_info(ARG(0)); u32 len = ARG(2), off = ARG(3);
    if (!f) { card_bad_read(c, "CARDReadAsync", ARG(0)); RET((u32)cres(cardfatal_on() ? R_FATAL : R_NOFILE)); return; }
    if (off + len > f->len) { RET((u32)cres(R_FATAL)); return; }
    memcpy(MP(ARG(1)), f->data + off, len); complete(ARG(4), R_READY); RET(R_READY);
}
HLE(CARDWriteAsync) { CTRACE("CARDWriteAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);  /* CARDFileInfo*, buf, length, offset, cb */
    CFile* f = by_info(ARG(0)); u32 len = ARG(2), off = ARG(3);
    if (!f) { RET((u32)cres(cardfatal_on() ? R_FATAL : R_NOFILE)); return; }
    if (off + len > f->len) { RET((u32)cres(R_FATAL)); return; }
    pw_flush();   /* an earlier write still pending */
    g_pw.on = 1; g_pw.n = fileno_of(f); g_pw.chan = g_cc; g_pw.buf = ARG(1); g_pw.len = len; g_pw.off = off;
    complete(ARG(4), R_READY); RET(R_READY);
}
HLE(CARDGetStatus) { pw_flush(); CTRACE("CARDGetStatus(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, fileNo, CARDStat* */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    int n = SARG(1); if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; }
    CFile* f = &g_f[n]; u32 s = ARG(2); memset(MP(s), 0, 0x6c);
    CTRACE("  status of file %d \"%s\": length %u, game %.4s, icon addr %08x, comment addr %08x", n, f->name, f->len, f->hdr, be32(f->hdr + 0x2c), be32(f->hdr + 0x3c));
    memcpy(MP(s), f->hdr + 8, 32); ST32(s + 0x20, f->len); ST32(s + 0x24, be32(f->hdr + 0x28));
    memcpy(MP(s + 0x28), f->hdr, 4); memcpy(MP(s + 0x2c), f->hdr + 4, 2); ST8(s + 0x2e, f->hdr[7]);
    u32 iconAddr = be32(f->hdr + 0x2c), ifmt = (f->hdr[0x30] << 8) | f->hdr[0x31], ispd = (f->hdr[0x32] << 8) | f->hdr[0x33];
    ST32(s + 0x30, iconAddr); ST16(s + 0x34, ifmt); ST16(s + 0x36, ispd); ST32(s + 0x38, be32(f->hdr + 0x3c));
    u32 off = iconAddr; const u32 NONE = 0xffffffffu;
    if (iconAddr == NONE) { ST32(s + 0x3c, NONE); ST32(s + 0x40, NONE); for (int i = 0; i < 8; i++) ST32(s + 0x44 + 4 * i, NONE); ST32(s + 0x64, NONE); ST32(s + 0x68, NONE); }
    else {
        u32 ob = NONE, obt = NONE; switch (f->hdr[7] & 3) {
            case 1: ob = off; obt = off + 96 * 32; off += 96 * 32 + 512; break;
            case 2: ob = off; off += 96 * 32 * 2; break; default: break; }
        ST32(s + 0x3c, ob); ST32(s + 0x40, obt);
        int c8 = 0; for (int i = 0; i < 8; i++) {
            u32 fm = (ifmt >> (2 * i)) & 3, oi = NONE;
            if (fm == 1) { oi = off; off += 32 * 32; c8 = 1; } else if (fm == 2 || fm == 3) { oi = off; off += 32 * 32 * 2; }
            ST32(s + 0x44 + 4 * i, oi);
        }
        if (c8) { ST32(s + 0x64, off); off += 512; } else ST32(s + 0x64, NONE);
        ST32(s + 0x68, off);
    }
    /* A save the game created but never gave an icon/comment (CARDSetStatus) reports both addresses as "none"; some games
     * (Dragon Ball Z Budokai 2) call that corrupt before reading it, although their own data is there.  Report the
     * comment and icon at the start of the file instead: the game then reads the data and repairs the save itself. */
    if (iconAddr == NONE && be32(f->hdr + 0x3c) == NONE) {   /* point at the first block the game actually wrote (where its comment is) */
        u32 b = 0; for (u32 o = 0; o + SECTOR <= f->len; o += SECTOR) { int nz = 0; for (u32 k = 0; k < 64 && !nz; k++) nz = f->data[o + k] != 0; if (nz) { b = o; break; } }
        ST32(s + 0x30, b + 64); ST32(s + 0x38, b);
    }
    RET(cok());
}
HLE(CARDSetStatusAsync) { pw_flush(); CTRACE("CARDSetStatusAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, fileNo, CARDStat*, cb */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    int n = SARG(1); if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; }
    CFile* f = &g_f[n]; u32 s = ARG(2);
    f->hdr[7] = LD8(s + 0x2e); put32(f->hdr + 0x2c, LD32(s + 0x30));
    put16(f->hdr + 0x30, LD16(s + 0x34)); put16(f->hdr + 0x32, LD16(s + 0x36)); put32(f->hdr + 0x3c, LD32(s + 0x38));
    put32(f->hdr + 0x28, card_now()); persist(f);
    complete(ARG(3), R_READY); RET(R_READY);
}

void hle_card_complete_hook(u32 result) { pw_flush(); g_result = (s32)result; }
void hle_card_complete_hook2(u32 chan, u32 result) { pw_flush(); g_card[chan == 1 ? 1 : 0].result = (s32)result; }   /* T62: on the card the callback was for */   /* result becomes visible when the callback fires */

/* more of the public CARD API (games that use them otherwise run the SDK's EXI driver against absent hardware) */
HLE(CARDCheckExAsync) { CTRACE("CARDCheckExAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (ARG(1)) ST32(ARG(1), 0); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } complete(ARG(2), R_READY); RET(R_READY); }   /* chan, s32* xferBytes, cb */
HLE(CARDFastOpen) { pw_flush(); CTRACE("CARDFastOpen(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr);   /* chan, fileNo, CARDFileInfo* */
    if (!is_fileno(ARG(1))) { info_unopened(ARG(2)); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } CFile* f = find(gstr(ARG(1))); if (!f) { RET((u32)cres(R_NOFILE)); return; } fill_fileinfo(ARG(2), SARG(0), fileno_of(f), f->len); RET(cok()); return; }
    RET((u32)fast_open(SARG(0), SARG(1), ARG(2)));
}
HLE(CARDGetAttributes) { CTRACE("CARDGetAttributes(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } int n = SARG(1); if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; } ST8(ARG(2), g_f[n].hdr[0x34]); RET(cok()); }
static s32 do_rename(const char* from, const char* to) {
    CFile* f = find(from); if (!f) return R_NOFILE; if (strlen(to) > 32) return R_NAMETOOLONG; if (find(to)) return R_EXIST;
    char p[700]; hostpath(f->name, p, sizeof p); if (!img_rw(g_cc)) remove(p);
    snprintf(f->name, sizeof f->name, "%s", to); memset(f->hdr + 8, 0, 32); memcpy(f->hdr + 8, to, strlen(to)); persist(f); return R_READY;
}
/* CARDSetAttributes(Async)(chan, fileNo, u8 attr[, cb]): the directory entry's permission byte (0x34). */
static s32 set_attr(int n, u32 a) { if (n < 0 || n >= MAXFILES || !g_f[n].used) return R_NOFILE; g_f[n].hdr[0x34] = (u8)a; persist(&g_f[n]); return R_READY; }
HLE(CARDSetAttributesAsync) { pw_flush(); CTRACE("CARDSetAttributesAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SETSTATUSEX") != NULL;   /* T99z58: __CARDSetStatusExAsync (see CARDSetAttributes) */
      if (!off && ARG(2) >= 0x80000000u && ARG(2) < 0x81800000u - 0x40u) { const int n = SARG(1);
          if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; }
          apply_dirent(n, MP(ARG(2))); complete(ARG(3), R_READY); RET(R_READY); return; } } s32 r = set_attr(SARG(1), ARG(2)); if (r == R_READY) complete(ARG(3), R_READY); else cres(r); RET((u32)r); }
HLE(CARDSetAttributes) { pw_flush(); CTRACE("CARDSetAttributes(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    /* T99z58 gc2pc_setstatusex: __CARDSetStatusEx(chan, fileNo, CARDDir*) has the same shape as CARDSetAttributes (a wrapper of its
     * Async version and __CARDSync) and can be named so; its third argument is an address, never an attribute byte.  It sets the
     * whole directory entry (the boot ROM's card screen names a copy and counts copies with it); before, the address's low byte
     * became the file's attributes.  GC2PC_NO_SETSTATUSEX=1: as before. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SETSTATUSEX") != NULL;
      if (!off && ARG(2) >= 0x80000000u && ARG(2) < 0x81800000u - 0x40u) { const int n = SARG(1);
          if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; }
          apply_dirent(n, MP(ARG(2))); RET((u32)cok()); return; } }
    RET((u32)cres(set_attr(SARG(1), ARG(2)))); }
HLE(CARDRenameAsync) { CTRACE("CARDRenameAsync(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } s32 r = do_rename(gstr(ARG(1)), gstr(ARG(2))); if (r == R_READY) complete(ARG(3), R_READY); else cres(r); RET(r); }   /* chan, old, new, cb */
HLE(CARDRename) { CTRACE("CARDRename(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } RET((u32)cres(do_rename(gstr(ARG(1)), gstr(ARG(2))))); }
HLE(CARDGetFastMode) { CTRACE("CARDGetFastMode(%x, %x, %x) lr=%08x", ARG(0), ARG(1), ARG(2), c->lr); RET(g_fast); }

/* EXI probing of the memory card slots.  The host card layer has one card, in slot A (EXI channel 0, device 0): a 251-block
 * card has device ID 0x00000010 (the size in Mbit).  Games that probe the slot themselves before using the card library
 * see it there.  Only reported when the card library is the host one - otherwise the game's own card driver would find a
 * card it cannot talk to. */
static int card_slot(u32 chan, u32 dev) { return g_card_hle && dev == 0 && (chan == 0 || (chan == 1 && slot_b())); }   /* T62: slot B when card_b is set */
HLE(EXIProbe) { RET(card_slot(ARG(0), 0) ? 1 : 0); }
HLE(EXIProbeEx) { RET(card_slot(ARG(0), 0) ? 1 : 0); }
HLE(EXIGetID) { int ok = card_slot(ARG(0), ARG(1)); if (ARG(2)) ST32(ARG(2), ok ? (u32)CARD_MBIT : 0u); RET(ok ? 1 : 0); }
/* Card queries the host card answers directly (when these ran as game code they read the SDK's control block, which
 * the host card never fills: "no memory card" / broken card) */
HLE(CARDGetSectorSize) { CTRACE("CARDGetSectorSize(%x, %x) lr=%08x", ARG(0), ARG(1), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } if (ARG(1)) ST32(ARG(1), SECTOR); RET(cok()); }   /* chan, u32* */
HLE(CARDGetMemSize) { CTRACE("CARDGetMemSize(%x, %x) lr=%08x", ARG(0), ARG(1), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } if (ARG(1)) ST16(ARG(1), card_mbit()); RET(cok()); }        /* chan, u16* (Mbit: 251 blocks) */
HLE(CARDGetEncoding) { CTRACE("CARDGetEncoding(%x, %x) lr=%08x", ARG(0), ARG(1), c->lr); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } if (ARG(1)) ST16(ARG(1), 0); RET(cok()); }       /* chan, u16* (ANSI) */
HLE(__CARDSync) { pw_flush(); if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; } if (g_result == R_BUSY && g_pend_polls > 0) { g_pend_polls = 0; g_result = g_pend_res; } RET((u32)(g_result == R_BUSY ? R_READY : g_result)); }
HLE(CARDFastDeleteAsync) { int n = SARG(1); u32 cb = ARG(2);   /* chan, fileNo, cb */
    if (!sel(SARG(0))) { RET((u32)R_NOCARD); return; }
    if (n < 0 || n >= MAXFILES || !g_f[n].used) { RET((u32)cres(R_NOFILE)); return; }
    char p[700]; file_path(&g_f[n], p, sizeof p); if (!(img_rw(g_cc) && !g_f[n].home[0])) remove(p); free(g_f[n].data); memset(&g_f[n], 0, sizeof g_f[n]);
    if (cm_on()) cm_changed(); else if (img_rw(g_cc)) img_write();
    complete(cb, R_READY); RET(R_READY);
}
/* a synchronous call is finished when it returns: pending write done, result final */
void hle_card_flush(void) { pw_flush(); int keep = g_cc; for (g_cc = 0; g_cc < 2; g_cc++) if (g_result == R_BUSY && g_pend_polls > 0) { g_pend_polls = 0; g_result = g_pend_res; } g_cc = keep; }

/* ------------------------------------------------------------ slot B (T62) */
/* one save (0x40-byte directory entry + data) into the selected card, if it belongs to this game; a later copy of the
 * same file name replaces an earlier one */
static CFile* load_gci_bytes(const u8* hdr, const u8* data, u32 len) {
    const int all = cm_on();   /* the launcher's card screen: every game's saves */
    if (!all && (memcmp(hdr, card_gameid(), 4) || memcmp(hdr + 4, card_gameid() + 4, 2))) return NULL;
    char nm[33]; snprintf(nm, sizeof nm, "%.32s", (const char*)hdr + 8);
    CFile* f = NULL;
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used && !strncmp(g_f[i].name, nm, 32) && (!all || !memcmp(g_f[i].hdr, hdr, 6))) { f = &g_f[i]; free(f->data); break; }
    if (!f) for (int i = 0; i < MAXFILES; i++) if (!g_f[i].used) { f = &g_f[i]; break; }
    if (!f) return NULL;
    memset(f, 0, sizeof *f); f->used = 1; memcpy(f->hdr, hdr, 0x40); snprintf(f->name, sizeof f->name, "%s", nm);
    f->len = len; f->data = (u8*)calloc(1, len ? len : 1); if (len) memcpy(f->data, data, len);
    return f;
}
static int load_gci_path(const char* path) {
    FILE* fp = fopen(path, "rb"); if (!fp) return 0;
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET); int ok = 0;
    if (sz >= 0x40) { u8* b = (u8*)malloc((size_t)sz); CFile* f = NULL; if (b && fread(b, 1, (size_t)sz, fp) == (size_t)sz) f = load_gci_bytes(b, b + 0x40, (u32)(sz - 0x40));
        if (f && cm_on()) snprintf(f->home, sizeof f->home, "%s", path);   /* written back to the same file */
        ok = f != NULL; free(b); }
    fclose(fp); return ok;
}
static int load_gci_dir(const char* dir) {
    int n = 0;
#ifdef _WIN32
    char pat[1100]; snprintf(pat, sizeof pat, "%s/*.gci", dir); struct _finddata_t fd; intptr_t h = _findfirst(pat, &fd);
    if (h != -1) { do { char p[1400]; snprintf(p, sizeof p, "%s/%s", dir, fd.name); n += load_gci_path(p); } while (_findnext(h, &fd) == 0); _findclose(h); }
#else
    DIR* d = opendir(dir); struct dirent* e;
    if (d) { while ((e = readdir(d))) { size_t l = strlen(e->d_name); if (l > 4 && !strcmp(e->d_name + l - 4, ".gci")) { char p[1400]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name); n += load_gci_path(p); } } closedir(d); }
#endif
    return n;
}
static unsigned be16c(const u8* p) { return (unsigned)(p[0] << 8) | p[1]; }
/* A Dolphin memory card image (e.g. MemoryCardA.USA.raw): 8 KB blocks.  Blocks 1 and 2 are two copies of the directory
 * (127 entries of 0x40 bytes, update counter at 0x1ffa), blocks 3 and 4 two copies of the block map (update counter at
 * 4, then from 0x0a one u16 per block starting with block 5: the next block of the file, 0xffff at its end).  The copy
 * with the higher counter is current, as in the SDK. */
static int load_card_image(const char* path) {
    const char slot = g_cc ? 'B' : 'A'; g_foreign_blk[g_cc] = g_foreign_files[g_cc] = 0;
    FILE* fp = fopen(path, "rb"); if (!fp) { fprintf(stderr, "[card] slot %c: cannot open %s\n", slot, path); return 0; }
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
    if (sz < 5 * SECTOR || sz % SECTOR) { fclose(fp); fprintf(stderr, "[card] slot %c: %s is not a memory card image\n", slot, path); return 0; }
    u8* img = (u8*)malloc((size_t)sz); int ok = img && fread(img, 1, (size_t)sz, fp) == (size_t)sz; fclose(fp);
    if (!ok) { free(img); return 0; }
    u32 nblk = (u32)(sz / SECTOR); g_img_blocks[g_cc] = nblk;
    const u8* dir = (s16)(be16c(img + 2 * SECTOR + 0x1ffa) - be16c(img + 1 * SECTOR + 0x1ffa)) > 0 ? img + 2 * SECTOR : img + 1 * SECTOR;
    const u8* bat = (s16)(be16c(img + 4 * SECTOR + 4) - be16c(img + 3 * SECTOR + 4)) > 0 ? img + 4 * SECTOR : img + 3 * SECTOR;
    int n = 0, all = 0;
    for (int e = 0; e < 127; e++) {
        const u8* d = dir + 0x40 * e;
        if (be32(d) == 0xffffffffu) continue;
        all++;
        u32 first = be16c(d + 0x36), cnt = be16c(d + 0x38);
        if (first < 5 || first >= nblk || cnt == 0 || cnt > nblk) continue;
        if (!cm_on() && (memcmp(d, card_gameid(), 4) || memcmp(d + 4, card_gameid() + 4, 2))) { g_foreign_blk[g_cc] += cnt; g_foreign_files[g_cc]++; continue; }   /* T99z99: another game's save */
        u8* data = (u8*)malloc((size_t)cnt * SECTOR); if (!data) continue;
        u32 b = first, k = 0;
        for (; k < cnt && b >= 5 && b < nblk; k++) { memcpy(data + (size_t)k * SECTOR, img + (size_t)b * SECTOR, SECTOR); b = be16c(bat + 0x0a + 2 * (b - 5)); }
        if (k == cnt && load_gci_bytes(d, data, cnt * SECTOR)) n++;
        free(data);
    }
    free(img);
    fprintf(stderr, "[card] slot %c: card image %s (%u blocks) holds %d file(s), %d loaded\n", slot, path, nblk - 5, all, n);
    return 1;
}
static void load_slot_b(void) {   /* g_cc == 1 */
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    const char* src = card_b_src(); struct stat st;
    if (stat(src, &st) == 0 && (st.st_mode & S_IFDIR)) fprintf(stderr, "[card] slot B: folder %s, %d save(s) for this game\n", src, load_gci_dir(src));
    else load_card_image(src);
    if (cm_on() || img_rw(1)) return;   /* the launcher writes to the inserted card itself (T99z99: a game too, to a card gc2pc made) */
    int w = load_gci_dir("saves_slotB");   /* what the game wrote to slot B before (the card itself is never changed) */
    if (w) fprintf(stderr, "[card] slot B: %d save(s) from saves_slotB\n", w);
}

static void load_slot_a_img(void) {   /* T99z99: the card in slot A (g_cc == 0) */
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    g_img_blocks[0] = 0; load_card_image(card_a_src());
}
/* ------------------------------------------------------------ T99z58 gc2pc_cardmenu (the GameCube menu launcher only) */
/* The launcher's Memory Card screen is the boot ROM's own card screen.  Slot A is the memory card "in the console": every
 * converted game's saves (Ports\<game>\saves\*.gci, each file stays where it is).  Slot B is the card the player inserts
 * from the launcher ("Insert a different memory card": launcher.cfg card_b=, a folder of .gci saves or a Dolphin card image).
 * The boot ROM reads a card's directory and block map from the card library's memory (__CARDBlock), which the real
 * CARDMount fills from the card; here CARDMount fills it from the files (cm_attach), and the library's two writes back to the
 * card (__CARDUpdateDir / __CARDUpdateFatBlock) take the change into the files instead (rt_hook_cardupdate).
 * Copies that the screen makes go to the saves folder of the converted game they belong to.  A card image in slot B is
 * written back whole, after a one-time copy <card>.before-gc2pc.  GC2PC_NO_CARDMENU=1: the screen sees no usable card. */
int hle_launcher_mode(void);
u32 hle_func_named(const char* name);
static int cm_on(void) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CARDMENU") != NULL; return !off && hle_launcher_mode(); }
static u32 g_cm_work[2];   /* the work area each slot was mounted with */
static int g_cm_dirty_img;
/* __CARDGetControlBlock: "lwz r0,d(r13)" (the library's initialised word), "lis/addi" (__CARDBlock), "mulli" (its size) */
static int cm_find_block(u32 r13) {
    if (g_cm.ok) return g_cm.ok > 0;
    g_cm.ok = -1; const u32 a = hle_func_named("__CARDGetControlBlock"); if (!a) return 0;
    u32 hi = 0; int hreg = -1;
    for (u32 k = 0; k < 48; k++) {
        const u32 w = LD32(a + 4 * k), op = w >> 26, rd = (w >> 21) & 31, ra = (w >> 16) & 31; const s32 imm = (s16)(w & 0xffff);
        if (op == 32 && ra == 13 && !g_cm.flag) g_cm.flag = r13 + (u32)imm;
        else if (op == 15 && ra == 0) { hi = (w & 0xffff) << 16; hreg = (int)rd; }
        else if (op == 14 && hreg >= 0 && (int)ra == hreg && !g_cm.base) g_cm.base = hi + (u32)imm;
        else if (op == 7 && !g_cm.stride) g_cm.stride = (u32)imm;
        if (op == 19 && ((w >> 1) & 0x3ff) == 16) break;   /* blr */
    }
    if (!g_cm.base || !g_cm.stride || !g_cm.flag || g_cm.stride < 0x8c || g_cm.stride > 0x200) { fprintf(stderr, "[card] T99z58: card screen: the card library's memory was not found\n"); return 0; }
    g_cm.r13 = r13; g_cm.ok = 1;
    fprintf(stderr, "[card] T99z58: card screen: card library at %08x (%u bytes per slot)\n", g_cm.base, g_cm.stride);
    return 1;
}
static void cm_sum(const u8* p, u32 n, u8* out) {   /* the SDK's __CARDCheckSum over n bytes: two 16-bit sums, of the words and of their complements */
    u16 cs = 0, ci = 0; for (u32 i = 0; i + 1 < n; i += 2) { const u16 v = (u16)(p[i] << 8 | p[i + 1]); cs += v; ci += (u16)~v; }
    if (cs == 0xffff) cs = 0;
    if (ci == 0xffff) ci = 0;
    put16(out, cs); put16(out + 2, ci);
}
/* the directory (8 KB) and the block map (8 KB) of the selected card, from its files: file n is directory entry n */
static u16 g_cm_counter = 1;
/* T99z64 gc2pc_cardperm: the GameCube menu's card screen says "The object inserted in Slot A cannot be used" when one file on the
 * card lacks the "public" permission (0x04).  Two of the user's saves (Pokemon XD 0x98, Fire Emblem: Path of Radiance 0x4b) have
 * permission bytes no SDK call makes (bits 0x01 / 0x02 / 0x80, no 0x04): one such file made the whole slot unusable.  The
 * screen's copy of the directory keeps only the SDK's bits (public, no copy, no move, global, company) and always "public"; the
 * save files are not changed for it.  GC2PC_NO_CARDPERM=1: the byte as in the file. */
static int g_cm_view = 0;   /* cm_build for the screen's copy (cm_publish), not for a card image written back */
static u8 cm_perm(u8 p) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CARDPERM") != NULL; return off ? p : (u8)((p & 0x7c) | 0x04); }
static void cm_build(u8* dir, u8* fat, u32 nblk) {
    memset(dir, 0xff, SECTOR); memset(fat, 0, SECTOR);
    u32 next = 5;
    for (int i = 0; i < MAXFILES; i++) {
        if (!g_f[i].used) continue;
        u8* e = dir + 0x40 * i; memcpy(e, g_f[i].hdr, 0x40);
        if (g_cm_view && e[0x34] != cm_perm(e[0x34])) {   /* T99z64 */
            static unsigned nl; if (nl++ < 8) fprintf(stderr, "[card] T99z64: %.6s \"%.32s\" has permission %02x (not a value the SDK makes): the card screen sees %02x\n", (char*)e, (char*)e + 8, e[0x34], cm_perm(e[0x34]));
            e[0x34] = cm_perm(e[0x34]); }
        const u32 cnt = g_f[i].len / SECTOR;
        if (!cnt || next + cnt > nblk) { put16(e + 0x36, 0xffff); put16(e + 0x38, 0); continue; }
        put16(e + 0x36, next); put16(e + 0x38, cnt);
        for (u32 b = 0; b < cnt; b++) put16(fat + 2 * (next + b), b + 1 < cnt ? next + b + 1 : 0xffff);
        next += cnt;
    }
    put16(dir + 0x1ffa, g_cm_counter); cm_sum(dir, 0x1ffc, dir + 0x1ffc);
    put16(fat + 4, g_cm_counter); put16(fat + 6, nblk - next); put16(fat + 8, next > 5 ? next - 1 : 4); cm_sum(fat + 4, SECTOR - 4, fat);
}
static void cm_publish(void) {   /* the selected card's directory and block map into the work area it was mounted with */
    const u32 wa = g_cm_work[g_cc]; if (!wa || !g_cm.ok || g_cm.ok < 0) return;
    static u8 dir[SECTOR], fat[SECTOR]; g_cm_counter++;
    g_cm_view = 1; cm_build(dir, fat, user_blocks() + 5); g_cm_view = 0;
    for (int k = 0; k < 2; k++) { memcpy(MP(wa + 0x2000 + 0x2000 * k), dir, SECTOR); memcpy(MP(wa + 0x6000 + 0x2000 * k), fat, SECTOR); }
    const u32 cb = g_cm.base + (u32)g_cc * g_cm.stride;
    ST32(cb + 0x84, wa + 0x2000); ST32(cb + 0x88, wa + 0x6000);
}
static void cm_attach(u32 chan, u32 work, u32 r13) {
    if (!cm_find_block(r13) || !work) return;
    g_cm_work[chan] = work;
    if (!LD32(g_cm.flag)) ST32(g_cm.flag, 1);
    const u32 cb = g_cm.base + chan * g_cm.stride;
    memset(MP(work), 0, 0x2000);   /* block 0 (the card's ID block): no serial, ANSI */
    ST32(cb + 0x00, 1); ST32(cb + 0x04, 0); ST16(cb + 0x08, (u16)card_mbit()); ST16(cb + 0x0a, 128); ST32(cb + 0x0c, SECTOR);
    ST16(cb + 0x10, (u16)(user_blocks() + 5)); ST32(cb + 0x80, work);
    cm_publish();
    int n = 0; for (int i = 0; i < MAXFILES; i++) n += g_f[i].used;
    fprintf(stderr, "[card] T99z58: card screen: slot %c holds %d save(s)\n", chan ? 'B' : 'A', n);
}
/* the folders next to the launcher's own (Ports\<game>), sorted by name */
static int cm_cmp(const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); }
const char* gc2pc_launcher_games_dir(void);   /* runtime/launcher.cpp: Ports\ (menu in the gc2pc folder) or .. (menu in Ports\<folder>) */
static const char* cm_gdir(void) { return gc2pc_launcher_games_dir(); }
static int cm_siblings(char (*out)[300], int max) {
    int n = 0;
#ifdef _WIN32
    char pat[700]; snprintf(pat, sizeof pat, "%s/*", cm_gdir()); struct _finddata_t fd; intptr_t h = _findfirst(pat, &fd);
    if (h != -1) { do { if ((fd.attrib & _A_SUBDIR) && fd.name[0] != '.' && n < max) snprintf(out[n++], 300, "%s", fd.name); } while (_findnext(h, &fd) == 0); _findclose(h); }
#else
    DIR* d = opendir(cm_gdir()); struct dirent* e;
    if (d) { while ((e = readdir(d))) { char p[1000]; struct stat st; snprintf(p, sizeof p, "%s/%s", cm_gdir(), e->d_name);
        if (e->d_name[0] != '.' && n < max && stat(p, &st) == 0 && (st.st_mode & S_IFDIR)) snprintf(out[n++], 300, "%s", e->d_name); } closedir(d); }
#endif
    qsort(out, (size_t)n, sizeof out[0], cm_cmp); return n;
}
/* slot A: the saves of every converted game (the folders next to the launcher's), at most 127 files and 2043 blocks */
static void cm_load_a(void) {
    if (slot_a_img()) { load_slot_a_img(); return; }   /* T99z99: a card in slot A instead of the games' saves */
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    static char dirs[512][300]; const int nd = cm_siblings(dirs, 512);
    for (int i = 0; i < nd; i++) { char t[300]; snprintf(t, sizeof t, "%s", dirs[i]); snprintf(dirs[i], 300, "%s/%s/saves", cm_gdir(), t); }
    int files = 0; for (int i = 0; i < nd; i++) files += load_gci_dir(dirs[i]);
    u32 blocks = 0; int kept = 0;
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { if (blocks + g_f[i].len / SECTOR > CARD_BLOCKS) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); continue; } blocks += g_f[i].len / SECTOR; kept++; }
    fprintf(stderr, "[card] T99z58: card screen: slot A = the converted games' saves: %d file(s), %u blocks%s\n", kept, blocks,
            kept < files ? " (a memory card holds 127 files / 2043 blocks: the rest are not shown)" : "");
}
/* where a save belongs: the saves folder of the converted game with its game code (port.json "id"), else the launcher's */
static void cm_home_for(const u8* hdr, const char* name, char* out, size_t n) {
    char id[7]; memcpy(id, hdr, 6); id[6] = 0;
    char safe[40]; int j = 0; for (int i = 0; name[i] && j < 38; i++) { char ch = name[i]; safe[j++] = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-' || ch == '.') ? ch : '_'; } safe[j] = 0;
    char found[300] = ""; static char dirs[512][300]; const int nd = cm_siblings(dirs, 512);
    for (int i = 0; i < nd && !found[0]; i++) {
        char pj[1000]; snprintf(pj, sizeof pj, "%s/%s/port.json", cm_gdir(), dirs[i]);
        FILE* fp = fopen(pj, "rb"); if (!fp) continue; char buf[2048]; const size_t r = fread(buf, 1, sizeof buf - 1, fp); fclose(fp); buf[r] = 0;
        char* q = strstr(buf, "\"id\""); if (q && (q = strchr(q + 4, '"')) && !strncmp(q + 1, id, 6)) snprintf(found, sizeof found, "%s/%s/saves", cm_gdir(), dirs[i]);
    }
    if (!found[0]) snprintf(found, sizeof found, "%s", g_save_dir);
    MKDIR(found); snprintf(out, n, "%s/%s-%s.gci", found, id, safe);
}
/* T99z99: a card image written back whole from the files (before: slot B on the GameCube Menu's card screen only).  The current
 * directory and block map are those with the higher update counter; the new ones get that counter + 1 in both copies, with the
 * SDK's checksums.  In a game the card's saves of other games are kept as they are (only this game's saves are loaded); the card
 * screen holds every file.  A card gc2pc did not make gets a one-time copy <card>.before-gc2pc first.  Written to <card>.tmp, then
 * put in place. */
static int img_place(u8* out, u8* dir, u8* fat, u32 nblk, u32* next, int* e, const u8* hdr, const u8* src_img, const u32* chain, const u8* data) {
    const u32 cnt = be16c(hdr + 0x38);
    if (*e >= MAXFILES || !cnt || *next + cnt > nblk) return 0;
    memcpy(dir + 0x40 * *e, hdr, 0x40); put16(dir + 0x40 * *e + 0x36, *next); put16(dir + 0x40 * *e + 0x38, cnt);
    for (u32 k = 0; k < cnt; k++) {
        put16(fat + 0x0a + 2 * (*next + k - 5), k + 1 < cnt ? *next + k + 1 : 0xffff);
        memcpy(out + (size_t)(*next + k) * SECTOR, chain ? src_img + (size_t)chain[k] * SECTOR : data + (size_t)k * SECTOR, SECTOR);
    }
    *next += cnt; (*e)++; return 1;
}
static void img_write(void) {
    const char* src = img_path(g_cc); if (!is_file(src)) return;
    FILE* fp = fopen(src, "rb"); if (!fp) return;
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
    if (sz < 5 * SECTOR || sz % SECTOR) { fclose(fp); return; }
    u8* img = (u8*)malloc((size_t)sz); const int ok = img && fread(img, 1, (size_t)sz, fp) == (size_t)sz; fclose(fp);
    if (!ok) { free(img); return; }
    struct stat st; char bak[1100]; snprintf(bak, sizeof bak, "%s.before-gc2pc", src);
    if (!made_card(src) && stat(bak, &st) != 0) { FILE* b = fopen(bak, "wb"); if (b) { fwrite(img, 1, (size_t)sz, b); fclose(b); } }
    const u32 nblk = (u32)(sz / SECTOR);
    const u32 dc1 = be16c(img + SECTOR + 0x1ffa), dc2 = be16c(img + 2 * SECTOR + 0x1ffa), bc1 = be16c(img + 3 * SECTOR + 4), bc2 = be16c(img + 4 * SECTOR + 4);
    const int d2 = (s16)(u16)(dc2 - dc1) > 0, b2 = (s16)(u16)(bc2 - bc1) > 0;
    const u8* odir = d2 ? img + 2 * SECTOR : img + SECTOR;
    const u8* obat = b2 ? img + 4 * SECTOR : img + 3 * SECTOR;
    const u32 dcnt = ((d2 ? dc2 : dc1) + 1) & 0xffff, bcnt = ((b2 ? bc2 : bc1) + 1) & 0xffff;
    u8* out = (u8*)malloc((size_t)sz); u32* chain = (u32*)malloc(sizeof(u32) * nblk);
    if (!out || !chain) { free(out); free(chain); free(img); return; }
    memcpy(out, img, (size_t)sz);
    u8* dir = out + SECTOR; u8* fat = out + 3 * SECTOR;
    memset(dir, 0xff, SECTOR); memset(fat, 0, SECTOR);
    u32 next = 5; int e = 0, lost = 0;
    if (!cm_on()) for (int k = 0; k < 127; k++) {   /* other games' saves on the card, as they were */
        const u8* d = odir + 0x40 * k; if (be32(d) == 0xffffffffu) continue;
        if (!memcmp(d, card_gameid(), 4) && !memcmp(d + 4, card_gameid() + 4, 2)) continue;   /* this game's: from the files below */
        const u32 first = be16c(d + 0x36), cnt = be16c(d + 0x38); if (first < 5 || first >= nblk || !cnt || cnt > nblk) continue;
        u32 b = first, got = 0; while (got < cnt && b >= 5 && b < nblk) { chain[got++] = b; b = be16c(obat + 0x0a + 2 * (b - 5)); }
        if (got != cnt) continue;
        if (!img_place(out, dir, fat, nblk, &next, &e, d, img, chain, NULL)) lost++;
    }
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) {
        u8 h[0x40]; memcpy(h, g_f[i].hdr, 0x40); put16(h + 0x38, g_f[i].len / SECTOR);
        if (!img_place(out, dir, fat, nblk, &next, &e, h, NULL, NULL, g_f[i].data)) lost++;
    }
    put16(dir + 0x1ffa, dcnt); cm_sum(dir, 0x1ffc, dir + 0x1ffc);
    put16(fat + 4, bcnt); put16(fat + 6, nblk - next); put16(fat + 8, next > 5 ? next - 1 : 4); cm_sum(fat + 4, SECTOR - 4, fat);
    memcpy(out + 2 * SECTOR, dir, SECTOR); memcpy(out + 4 * SECTOR, fat, SECTOR);
    if (!cm_on()) { g_foreign_blk[g_cc] = 0; g_foreign_files[g_cc] = 0;
        for (int k = 0; k < e; k++) { const u8* d = dir + 0x40 * k;
            if (memcmp(d, card_gameid(), 4) || memcmp(d + 4, card_gameid() + 4, 2)) { g_foreign_blk[g_cc] += be16c(d + 0x38); g_foreign_files[g_cc]++; } } }
    g_img_blocks[g_cc] = nblk;
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", src);
    fp = fopen(tmp, "wb"); int wrote = 0;
    if (fp) { wrote = fwrite(out, 1, (size_t)sz, fp) == (size_t)sz; if (fclose(fp)) wrote = 0; }
    if (wrote && rename(tmp, src) != 0) { remove(src); wrote = rename(tmp, src) == 0; }
    if (!wrote) { remove(tmp); fprintf(stderr, "[card] T99z99: the card in slot %c (%s) could not be written\n", g_cc ? 'B' : 'A', src); }
    else { static unsigned n; if (n++ < 20) fprintf(stderr, "[card] T99z99: the card in slot %c (%s) was written: %d file(s), %u blocks free%s\n",
                                                     g_cc ? 'B' : 'A', src, e, nblk - next, lost ? " (some files did not fit!)" : ""); }
    free(out); free(chain); free(img);
}
static void cm_changed(void) { if (img_rw(g_cc)) img_write(); cm_publish(); }
/* a directory entry the program set (__CARDSetStatusEx: a copy's game code, name, icons, attributes, copy count) into file i */
static void apply_dirent(int i, const u8* e) {
    u8 h[0x40]; memcpy(h, e, 0x40); memcpy(h + 0x36, g_f[i].hdr + 0x36, 4);   /* the file's own block fields */
    if (h[0x34] == cm_perm(g_f[i].hdr[0x34])) h[0x34] = g_f[i].hdr[0x34];   /* T99z64: the screen's view of the permission is not a change */
    if (!memcmp(h, g_f[i].hdr, 0x40)) return;
    const int moved = memcmp(h, g_f[i].hdr, 6) || memcmp(h + 8, g_f[i].hdr + 8, 32);
    char old[700]; file_path(&g_f[i], old, sizeof old);
    memcpy(g_f[i].hdr, h, 0x40); snprintf(g_f[i].name, sizeof g_f[i].name, "%.32s", (char*)h + 8);
    if (moved) {
        if (!cm_on()) g_f[i].home[0] = 0;                                   /* a game: <name>.gci in its saves folder */
        else if (g_cc == 0) { if (!slot_a_img()) cm_home_for(h, g_f[i].name, g_f[i].home, sizeof g_f[i].home); }   /* that game's saves folder (T99z99: not with a card in slot A) */
        else if (g_f[i].home[0]) cm_new_home(&g_f[i]);                    /* the inserted folder card */
        char now[700]; file_path(&g_f[i], now, sizeof now);
        if (strcmp(old, now) && !(img_rw(g_cc) && !g_f[i].home[0])) remove(old);
    }
    persist(&g_f[i]);
}
/* __CARDUpdateDir(chan, cb) / __CARDUpdateFatBlock(chan, fat, cb): the screen changed the directory in memory (a copy's
 * game code, name, icons, attributes...): those go into the files */
int rt_hook_cardupdate(Ctx* c, int what) {
    if (!cm_on() || !g_cm.ok || g_cm.ok < 0) return 0;
    const s32 chan = SARG(0); const u32 cb = what == 1 ? ARG(1) : ARG(2);
    if (!sel(chan)) { RET((u32)R_NOCARD); return 1; }
    if (what == 1) {
        const u32 dir = LD32(g_cm.base + (u32)chan * g_cm.stride + 0x84);
        for (int i = 0; i < MAXFILES; i++) {
            const u8* e = MP(dir + 0x40 * (u32)i);
            if (!g_f[i].used) continue;
            if (be32(e) == 0xffffffffu) { char p[700]; file_path(&g_f[i], p, sizeof p); if (!((g_cc == 1 || img_rw(g_cc)) && !g_f[i].home[0])) remove(p); free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); continue; }
            apply_dirent(i, e);
        }
    }
    cm_changed();
    if (cb) hle_queue_card_callback(cb, (u32)chan, R_READY);
    RET(R_READY); return 1;
}
void hle_card_set_diskid(u32 chan, u32 id) {   /* __CARDSetDiskID(chan, DVDDiskID*): the game the next requests are about */
    if (chan > 1) return;
    if (id >= 0x80000000u && id < 0x81800000u) { memcpy(g_cm_id[chan], MP(id), 6); g_cm_have_id[chan] = 1; } else g_cm_have_id[chan] = 0;
}
/* the launcher inserted a different card into slot B ("" = take it out): the boot ROM sees it at its next look */
void hle_card_insert_b(const char* path) {
    cs_resolve(path ? path : "", g_card_b, sizeof g_card_b);   /* T99z99: relative to the gc2pc folder */
    const int keep = g_cc; g_cc = 1;
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    g_img_blocks[1] = 0; if (g_card_b[0]) load_slot_b();
    if (g_cm.ok > 0) ST32(g_cm.base + g_cm.stride + 0x00, 0);   /* the old card is out: the screen mounts the new one */
    g_cm_work[1] = 0; g_cc = keep; g_b_gap = 30;
    fprintf(stderr, "[card] T99z58: slot B: %s\n", g_card_b[0] ? g_card_b : "no card");
}
void cm_new_home(CFile* f) {
    if (g_cc == 0) { if (!slot_a_img()) cm_home_for(f->hdr, f->name, f->home, sizeof f->home); return; }   /* T99z99: a card in slot A keeps it */
    const char* src = card_b_src(); struct stat st;
    if (src[0] && stat(src, &st) == 0 && (st.st_mode & S_IFDIR)) {
        char safe[40]; int j = 0; for (int k = 0; f->name[k] && j < 38; k++) { char ch = f->name[k]; safe[j++] = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-' || ch == '.') ? ch : '_'; } safe[j] = 0;
        snprintf(f->home, sizeof f->home, "%s/%.6s-%s.gci", src, (char*)f->hdr, safe);
    }
}

/* T99z99: the GameCube Menu put a card into slot A ("" = taken out: slot A is the converted games' saves again) */
void hle_card_insert_a(const char* path) {
    g_slots_read = 1; cs_resolve(path ? path : "", g_card_a, sizeof g_card_a);
    const int keep = g_cc; g_cc = 0;
    for (int i = 0; i < MAXFILES; i++) if (g_f[i].used) { free(g_f[i].data); memset(&g_f[i], 0, sizeof g_f[i]); }
    g_img_blocks[0] = 0; g_foreign_blk[0] = g_foreign_files[0] = 0;
    if (g_cm.ok > 0) ST32(g_cm.base + 0x00, 0);   /* the old card is out: the screen mounts the new one */
    g_cm_work[0] = 0; g_cc = keep; g_a_gap = 30;
    fprintf(stderr, "[card] T99z99: slot A: %s\n", g_card_a[0] ? g_card_a : "the converted games' saves");
}
/* T99z99: a new, formatted 2043-block memory card image as Dolphin makes it: block 0 the card's header (serial number, format time,
 * size 128 Mbit, ANSI, checksums), blocks 1-2 the directory, 3-4 the block map, then 2043 free blocks.  0 = made. */
int hle_card_make_image(const char* path) {
    const u32 nblk = 2048; u8* img = (u8*)malloc((size_t)nblk * SECTOR); if (!img) return -1;
    memset(img, 0xff, (size_t)nblk * SECTOR);
    const u64 now = (u64)((s64)time(NULL) - 946684800) * 40500000ull;   /* the console clock: ticks since 2000 */
    u8* h = img; for (int i = 0; i < 12; i++) h[i] = (u8)((u8)(now >> ((i % 8) * 8)) ^ (u8)(0x5a + i * 17));   /* a serial number */
    put32(h + 0x0c, (u32)(now >> 32)); put32(h + 0x10, (u32)now);
    put32(h + 0x14, 0); put32(h + 0x18, 0); put32(h + 0x1c, 0); put16(h + 0x20, 0); put16(h + 0x22, nblk / 16); put16(h + 0x24, 0);
    cm_sum(h, 0x1fc, h + 0x1fc);
    for (int k = 1; k <= 2; k++) { u8* d = img + k * SECTOR; put16(d + 0x1ffa, (u32)(k - 1)); cm_sum(d, 0x1ffc, d + 0x1ffc); }
    for (int k = 3; k <= 4; k++) { u8* b = img + k * SECTOR; memset(b, 0, SECTOR); put16(b + 4, (u32)(k - 3)); put16(b + 6, nblk - 5); put16(b + 8, 4); cm_sum(b + 4, SECTOR - 4, b); }
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* fp = fopen(tmp, "wb"); int ok = 0;
    if (fp) { ok = fwrite(img, 1, (size_t)nblk * SECTOR, fp) == (size_t)nblk * SECTOR; if (fclose(fp)) ok = 0; }
    free(img);
    if (!ok || rename(tmp, path) != 0) { remove(tmp); fprintf(stderr, "[card] T99z99: could not make the memory card %s\n", path); return -1; }
    fprintf(stderr, "[card] T99z99: new memory card %s (2043 blocks)\n", path);
    return 0;
}
