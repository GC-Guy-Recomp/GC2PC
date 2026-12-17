/* T99z58 gc2pc_launcher: the GameCube menu launcher.
 *
 * The launcher is the user's own GameCube boot ROM menu program (BS2), converted by gc2pc like a game from a folder that
 * tools/bios.py makes out of the user's BIOS file (sys/main.dol + sys/gc2pc_empty_drive).  Launcher mode is on when that
 * folder is running (hle_launcher_mode(), vi_dvd_pad.c).  Nothing here runs for a game.
 *
 * The BIOS menu itself is unchanged (Game Play, Options, Calendar, Memory Card).  On its main screen:
 *   - A with the cursor in the middle of the cube opens the Games menu: the converted games as discs, 2D box art or 3D box
 *     art (Launcher Settings > View games as).  A spins the disc and drops it into the drive (T99z62), as on a
 *     GameCube: the BIOS reads the disc, and Game Play shows its banner ("Press START to begin!"); START there starts it.  The
 *     disc's own loader is answered by gc2pc's (extra.c gc2pc_bsloader), whose close() starts the converted game.
 *     Start plays it at once.  B goes back.
 *   - X opens the Launcher Settings page: convert games, add a game folder / disc image, universal settings, texture packs,
 *     download game art (GameTDB by game ID: front cover, 3D box, disc; T99z62), and the Games view.  The actions run GameCube_Menu_tools.ps1 in the
 *     gc2pc folder.
 *   - The A / X buttons are shown at the top right with what they do (T99z59: no "Games" lettering in the middle of the cube).
 *   - Memory Card is the BIOS's own card screen: slot A = every converted game's saves, slot B = the card inserted with Y
 *     ("Insert a different memory card": a Dolphin card image or a folder of .gci saves).  hle/card.c gc2pc_cardmenu.
 * The BIOS settings memory (SRAM) is kept in sram.bin next to the launcher.  GC2PC_NO_LAUNCHER=1: the BIOS menu runs unchanged.
 *
 * T99z70 gc2pc_gbacarts: Game Boy games for the Game Boy Player.  Launcher Settings > "Game Boy games..." adds a folder of Game
 * Boy Advance ROMs to the Game Boy library (gc2pc\GBA\<game>\gba.json + art: cover2d.png, cover3d.png, cart.png), chooses the
 * Game Boy Advance BIOS file and gets box art (GameCube_Menu_tools.ps1 GbaImport / GbaBios / GbaArt / GbaArtFolder).  On the Games
 * page, with the Game Boy Player disc under the cursor or in the drive, Y opens the Game Boy page: the same kind of carousel, of
 * cartridges, 2D or 3D boxes (Launcher Settings > View games as).  A puts the cartridge into the Game Boy Player (and the Player's
 * disc into the drive); Start plays at once.  The Player is started as before, with GC2PC_GBA_CART = the cartridge's folder (and
 * GC2PC_GBA_BIOS); launcher.cfg keeps the cartridge (gba_cart=).  Nothing changes for the other games or the disc flow.
 * GC2PC_NO_GBACARTS=1: no Game Boy page, no Settings entry, nothing passed to the Player.
 * T99z82 gc2pc_lastdisc: the disc stays in the drive, as on a GameCube.  The game whose disc was put in last is kept in launcher.cfg
 * (disc=<its folder name in Ports>); when the menu starts again and the BIOS has finished starting, that disc is put back into the
 * drive (no animation; Game Play on the menu starts it).  When that game is no longer installed the drive stays empty and the line
 * is cleared.  GC2PC_NO_LASTDISC=1: the drive always starts empty, as before.
 * T99z71: Y is offered only once the Player's disc is in the drive; a page that opens another page draws it in the same frame
 * (the BIOS screen showed for a frame between them); a cartridge without its own picture gets the game's logo (art\logo.png) on
 * a plain label instead of the box art. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <cmath>
#include <cfloat>
#include <cctype>
#include <vector>
#include <utility>
#include <initializer_list>
#include <algorithm>
#include <filesystem>
#include <functional>
#include <thread>
#include <mutex>
#include <SDL3/SDL.h>
#include <aurora/aurora.h>
#include <aurora/imgui.h>

extern "C" void hle_card_insert_b(const char* path);   /* hle/card.c: a card into slot B ("" = out) */
extern "C" void hle_card_insert_a(const char* path);   /* T99z99: a card into slot A ("" = the converted games' saves) */
extern "C" int hle_card_make_image(const char* path);  /* T99z99: a new formatted 2043-block card */
extern "C" int hle_bsloader_seen(void);                  /* hle/extra.c: the boot ROM read the inserted disc's loader */
extern "C" int hle_bsloader_ever(void);                  /* hle/extra.c: ... at least once in this run (T99z63) */
extern "C" uint8_t* g_mem;
extern "C" int hle_launcher_mode(void);
extern "C" int hle_dvd_empty(void);
extern "C" void hle_launcher_insert(const char* game_dir);
extern "C" int gc2pc_handoff_prepare(void* hwnd);                /* win_restart.cpp: T99z62 gc2pc_handoff */
extern "C" int gc2pc_handoff_wait(unsigned ms, unsigned pid);
/* T99z97 gc2pc_pads (runtime/platform_aurora.cpp): the controllers and their settings in controllers.ini */
int gc2pc_pads_count();
int gc2pc_pads_port_index(int port);
SDL_Gamepad* gc2pc_pads_gamepad(int i);
std::string gc2pc_pads_key(int i);
std::string gc2pc_pads_name(const std::string& key);
std::string gc2pc_pads_player(int p);
void gc2pc_pads_set_player(int p, const std::string& v);
std::string gc2pc_pads_light_default();
void gc2pc_pads_set_light_default(const std::string& v);
bool gc2pc_pads_cal_get(const std::string& key, int stick, float cal[7]);
void gc2pc_pads_cal_set(const std::string& key, const char* name, const float* main_cal, const float* c_cal);
bool gc2pc_pads_parse_rgb(const std::string& v, uint8_t& r, uint8_t& g, uint8_t& b);
void gc2pc_pads_preview_light(const std::string& v);
void gc2pc_ini_set_file(const std::string& path, const char* key, const std::string& val);
static bool pads_page_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_PADPROFILE") == NULL; return v != 0; }
static bool strcasecmp_ascii(const std::string& a, const char* b) { size_t i = 0; for (; i < a.size() && b[i]; i++) if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return true; return !(i == a.size() && !b[i]); }

namespace {
bool on() {
    static int v = -1;
    if (v < 0) v = !getenv("GC2PC_NO_LAUNCHER") && hle_launcher_mode() ? 1 : 0;
    return v == 1;
}
uint8_t* ram(uint32_t a) { return g_mem + (a & 0x01ffffffu); }
uint32_t rd32(uint32_t a) { const uint8_t* m = ram(a); return (uint32_t)m[0] << 24 | (uint32_t)m[1] << 16 | (uint32_t)m[2] << 8 | m[3]; }

const uint8_t kGamesTitle[3200] = {   /* "Games", 200x32 GX I4, our own lettering (Poppins Bold, OFL) */
#include "launcher_games_title_i4.inc"
};

unsigned g_frame = 0, g_label_used = 0;

/* ---------------------------------------------------------------- the BIOS menu's state
 * One word: 0 = cursor in the middle, odd = cursor on a face (3 Memory Card, 5 Options, 7 Calendar), the next even value = that
 * face opened.  Known per BIOS build by a code word (NTSC 1.2 so far); unknown builds get no Games / Settings buttons yet. */
uint32_t g_state_addr = 0;
bool g_state_checked = false;
void find_state() {
    g_state_checked = true;
    /* every BIOS build (NTSC 1.0/1.1/1.2, PAL 1.0/1.1/1.2): the menu keeps its state in one word next to its small data (r13 + d).
     * The places that read or write it are recognised by the code around them (24 instructions with addresses and offsets left
     * out, as CRC-32s taken from NTSC 1.2); d is the offset most of them use.  r13 comes from the program's start (lis/ori r13). */
    static const uint32_t kUse[] = {0x07bd6795u,0x0951b340u,0x0d616884u,0x2464b534u,0x296ffe31u,0x2def5a2cu,0x35775a67u,0x38161dfcu,0x59925862u,0x69a84cf4u,0x7ce0fe37u,0x810117ceu,
                                    0x87ecaad8u,0x8b1c2eb7u,0x8d42816eu,0x93118a52u,0x94220b31u,0xacd7d839u,0xb4180dc2u,0xbf831b35u,0xc340b542u,0xe4f37b57u,0xfbe28f2eu};
    auto mask = [](uint32_t w) -> uint32_t { const uint32_t op = w >> 26, ra = (w >> 16) & 31;
        if (op == 16 || op == 18) return w & 0xfc000003u;
        if ((op >= 32 && op <= 55) || op == 14 || op == 15 || op == 24 || op == 25) return (ra == 13 || ra == 2 || ra == 0 || op == 14 || op == 15 || op == 24 || op == 25) ? (w & 0xffff0000u) : w;
        return w; };
    auto crc32w = [&](uint32_t at) { uint32_t c = 0xffffffffu;
        for (uint32_t j = 0; j < 24; j++) { const uint32_t w = mask(rd32(at + 4 * j)); for (int k = 3; k >= 0; k--) { c ^= (w >> (8 * k)) & 0xff; for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u))); } }
        return ~c; };
    uint32_t r13 = 0;
    for (uint32_t a = 0x81300000u; a < 0x81300400u && !r13; a += 4) { const uint32_t w = rd32(a), w2 = rd32(a + 4);
        if ((w >> 26) == 15 && ((w >> 21) & 31) == 13 && ((w >> 16) & 31) == 0) r13 = ((w & 0xffffu) << 16) + ((w2 >> 26) == 24 ? (w2 & 0xffffu) : (uint32_t)(int32_t)(int16_t)(w2 & 0xffffu)); }
    int best = 0; uint16_t bestd = 0; std::vector<std::pair<uint16_t, int>> votes;
    for (uint32_t a = 0x81300000u + 48; r13 && a < 0x81480000u; a += 4) {
        const uint32_t w = rd32(a); if ((w >> 16) != 0x800du && (w >> 16) != 0x900du) continue;
        const uint32_t c = crc32w(a - 48); bool hit = false; for (uint32_t k : kUse) hit |= k == c; if (!hit) continue;
        const uint16_t d = (uint16_t)(w & 0xffffu); bool in = false;
        for (auto& v : votes) if (v.first == d) { v.second++; in = true; if (v.second > best) { best = v.second; bestd = d; } }
        if (!in) { votes.push_back({d, 1}); if (best < 1) { best = 1; bestd = d; } }
    }
    if (best >= 8) { g_state_addr = r13 + (uint32_t)(int32_t)(int16_t)bestd;
        fprintf(stderr, "[launcher] T99z58: BIOS menu state at %08x (r13 %08x, found at %d places)\n", g_state_addr, r13, best); return; }
    fprintf(stderr, "[launcher] T99z58: the BIOS menu's state was not found (%d places): the Games and Launcher Settings buttons are off\n", best);
}
int menu_state() { if (!g_state_checked) find_state(); return g_state_addr ? (int)rd32(g_state_addr) : -1; }
/* the main cube is on screen: its face labels (200x32 textures) were drawn just now and no face is open */
bool main_menu() { const int st = menu_state(); return st >= 0 && st < 16 && (st == 0 || (st & 1)) && g_frame - g_label_used <= 3; }
/* T99z65 gc2pc_bootgate: Games (A) and Launcher Settings (X) only once the BIOS has finished starting: the cube has flown in and
 * the BIOS shows its own "Menu Selection" line.  The cube's labels are drawn while it is still flying in, so main_menu() is true
 * ~1.7 s too early; A there opened the Games page over the start-up.  The BIOS's start-up step is the word 0x3c before the menu
 * state (1 logo, 4 cube flying in, 5 menu ready: NTSC 1.2); a BIOS where that word does not read 4 then 5 gets the menu after
 * 2.5 s of the cube's labels on screen.  Once ready it stays ready.  GC2PC_NO_BOOTGATE=1: the pages open as soon as the labels
 * show, as before. */
bool g_bios_ready = false;
void bootgate_frame() {
    if (g_bios_ready) return;
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BOOTGATE") != NULL;
    if (off) { g_bios_ready = true; return; }
    if (menu_state() < 0) return;
    static bool seen4 = false, odd = false; static unsigned shown = 0;
    const uint32_t step = rd32(g_state_addr - 0x3c);
    if (step > 16) odd = true;
    if (step == 4) seen4 = true;
    shown = main_menu() ? shown + 1 : 0;
    const bool by_step = !odd && seen4 && step == 5, by_time = shown >= 150;
    if (by_step || by_time) { g_bios_ready = true; fprintf(stderr, "[launcher] T99z65: the BIOS has finished starting (frame %u, %s): Games and Launcher Settings open now\n", g_frame, by_step ? "its start-up step" : "the labels' time on screen"); }
}

/* ---------------------------------------------------------------- games and their art */
struct Game {
    std::string title, id, exe, dir, game_dir;
    int disc_no = 0;   /* T99z83: boot.bin byte 6 (0 = first disc) */
    ImTextureID banner = 0, disc = 0, box2d = 0, box3d = 0;
    float box2d_aspect = 0.7f, box3d_aspect = 0.8f;
};
std::vector<Game> g_games;
int g_sel = 0, g_inserted = -1; unsigned g_insert_frame = 0;
/* T99z70: the Game Boy library */
bool gbacarts_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_GBACARTS") == NULL; return v != 0; }
bool is_player(const Game& g) { return g.id.size() >= 3 && g.id.compare(0, 3, "UGP") == 0; }   /* Game Boy Player Start-Up Disc (UGPE01, UGPP01, UGPJ01) */
struct Cart {
    std::string title, code, dir; bool converted = false;
    int sys = 0;   /* T99z85: 0 Game Boy Advance, 1 Game Boy Color, 2 Game Boy (gba.json "system") */
    ImTextureID box2d = 0, box3d = 0, cart = 0, logo = 0;
    float box2d_aspect = 0.92f, box3d_aspect = 0.8f, cart_aspect = 1.63f, logo_aspect = 2.f;
};
std::vector<Cart> g_carts;
int g_csel = 0;
std::string g_cart_dir, g_gba_bios;   /* the cartridge in the Game Boy Player (its folder), the GBA BIOS file (launcher.cfg) */
bool g_carts_scanned = false;
/* T99z85 gc2pc_gbclists: Game Boy and Game Boy Color games in the library too, each system in its own list: Y on the Games list opens
 * the Game Boy Advance list, Y there the Game Boy Color list, then the Game Boy list, then back to the GameCube games.  The Player
 * gets the Game Boy Color BIOS for them (like the real Game Boy Player), or the Game Boy BIOS for the original Game Boy games when
 * Launcher Settings > Game Boy games > "Original Game Boy games' colours" is "Original green".  GC2PC_NO_GBCLISTS=1: one list, Y
 * goes back as before (the Game Boy and Game Boy Color games still get their BIOS). */
bool gbclists_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_GBCLISTS") == NULL; return v != 0; }
/* T99z88 gc2pc_romfolders (GC2PC_NO_ROMFOLDERS=1: off): Launcher Settings > "ROM folders..." chooses each system's games folder on its
 * own (GameCube, Game Boy Advance, Game Boy Color, Game Boy; launcher.cfg rom_gc= rom_gba= rom_gbc= rom_gb=, written by
 * GameCube_Menu_tools.ps1 RomFolder<GC|GBA|GBC|GB>).  It replaces the one "Add Game Boy games folder..." prompt for all three Game
 * Boy systems. */
bool romfolders_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_ROMFOLDERS") == NULL; return v != 0; }
std::string g_rom_dir[4];   /* launcher.cfg rom_gc= rom_gba= rom_gbc= rom_gb= (empty: Roms\<GC|GBA|GBC|GB> next to gc2pc) */
int g_gbsys = 0;   /* the list on the Game Boy page: 0 Game Boy Advance, 1 Game Boy Color, 2 Game Boy */
std::string g_gbc_bios, g_gb_bios; bool g_gb_green = false;   /* launcher.cfg gbc_bios= gb_bios= (GameCube_Menu_tools.ps1), gb_colours= */
const char* gb_sys_name(int sys) { return sys == 1 ? "Game Boy Color" : sys == 2 ? "Game Boy" : "Game Boy Advance"; }
int cart_in() { for (size_t i = 0; i < g_carts.size(); i++) if (g_carts[i].dir == g_cart_dir) return (int)i; return -1; }
int player_index() { for (size_t i = 0; i < g_games.size(); i++) if (is_player(g_games[i])) return (int)i; return -1; }
bool g_scanned = false;
enum View { VIEW_DISC = 0, VIEW_BOX2D = 1, VIEW_BOX3D = 2 };
int g_view = VIEW_DISC;
/* T99z83 gc2pc_uiopt: the Games list's UI options (Z on the Games or Game Boy list; launcher.cfg): layout carousel / grid and the
 * grid's games per row; multi-disc games listed once (their first disc) or once per disc; the Game Boy Player's disc put into the
 * drive along with a cartridge (Launcher Settings > Game Boy games).  GC2PC_NO_UIOPT=1: no Z menu, no grid, every disc listed. */
bool uiopt_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_UIOPT") == NULL; return v != 0; }
enum Layout { LAYOUT_CAROUSEL = 0, LAYOUT_GRID = 1 };
int g_layout = LAYOUT_CAROUSEL, g_grid_cols = 5;
bool g_md_once = true, g_gbp_autoload = false;

std::string ini_value(const std::string& path, const char* key) {
    FILE* f = fopen(path.c_str(), "rb"); if (!f) return {};
    char line[1400]; std::string v; const size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) if (!strncmp(line, key, kl) && line[kl] == '=') { v = line + kl + 1; break; }
    fclose(f);
    while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}
std::string g_last_disc;   /* T99z82: the folder name (in Ports) of the game whose disc was put in last (launcher.cfg disc=) */
bool lastdisc_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_LASTDISC") == NULL; return v != 0; }
std::string g_card_b_path;   /* the memory card in slot B ("Insert a different memory card"): a card image or a folder of .gci saves */
long long g_cfg_mtime = -1;
/* T99z99 gc2pc_cardslots: the cards "in the console" for every game and this menu: memorycards.ini (gc2pc folder) slot_a= / slot_b=.
 * Before that file exists, slot B is launcher.cfg's card_b= as before.  GC2PC_NO_CARDSLOTS=1: launcher.cfg card_b= only. */
bool cardslots_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_CARDSLOTS") == NULL; return v != 0; }
std::string g_card_a_path; long long g_cards_mtime = -2;
long long file_mtime(const char* p);
void load_cards(const std::string& cfg_b) {
    std::string a, b = cfg_b;
    if (cardslots_on() && file_mtime("memorycards.ini") >= 0) { a = ini_value("memorycards.ini", "slot_a"); b = ini_value("memorycards.ini", "slot_b"); }
    g_cards_mtime = file_mtime("memorycards.ini");
    if (a != g_card_a_path) { g_card_a_path = a; hle_card_insert_a(a.c_str()); }
    if (b != g_card_b_path) { g_card_b_path = b; hle_card_insert_b(b.c_str()); }
}
void save_cards() {   /* memorycards.ini: the two slots (other lines kept) */
    std::vector<std::string> keep;
    if (FILE* f = fopen("memorycards.ini", "rb")) { char line[1400];
        while (fgets(line, sizeof line, f)) { std::string l = line; while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (l.empty() || l[0] == ';' || !l.compare(0, 7, "slot_a=") || !l.compare(0, 7, "slot_b=")) continue; keep.push_back(l); }
        fclose(f); }
    if (FILE* f = fopen("memorycards.ini", "wb")) {
        fprintf(f, "; gc2pc: the memory cards in the console, for every converted game and the GameCube Menu (paths: the gc2pc folder or full paths).\r\n"
                   "; slot_a empty: slot A is each game's own saves folder.  slot_b empty: no card.  A game's own card_b= (its Memory cards window) wins for slot B.\r\n");
        fprintf(f, "slot_a=%s\r\nslot_b=%s\r\n", g_card_a_path.c_str(), g_card_b_path.c_str());
        for (const std::string& l : keep) fprintf(f, "%s\r\n", l.c_str());
        fclose(f); }
    g_cards_mtime = file_mtime("memorycards.ini");
}
long long file_mtime(const char* p) { std::error_code ec; const auto t = std::filesystem::last_write_time(p, ec); return ec ? -1 : (long long)t.time_since_epoch().count(); }
void load_cfg() {
    const std::string v = ini_value("launcher.cfg", "view"); g_view = v == "box2d" ? VIEW_BOX2D : v == "box3d" ? VIEW_BOX3D : VIEW_DISC;
    { const std::string l = ini_value("launcher.cfg", "layout"), c = ini_value("launcher.cfg", "grid_cols"), m = ini_value("launcher.cfg", "multidisc"), a = ini_value("launcher.cfg", "gbp_autoload");   /* T99z83 */
      g_layout = uiopt_on() && l == "grid" ? LAYOUT_GRID : LAYOUT_CAROUSEL;
      g_grid_cols = c.empty() ? 5 : std::max(3, std::min(8, atoi(c.c_str())));
      g_md_once = uiopt_on() && m != "each"; g_gbp_autoload = a == "1"; }
    load_cards(ini_value("launcher.cfg", "card_b"));   /* T99z99: memorycards.ini (launcher.cfg card_b= before it exists) */
    g_cart_dir = ini_value("launcher.cfg", "gba_cart"); g_gba_bios = ini_value("launcher.cfg", "gba_bios");   /* T99z70 */
    g_last_disc = ini_value("launcher.cfg", "disc");   /* T99z82 */
    g_gbc_bios = ini_value("launcher.cfg", "gbc_bios"); g_gb_bios = ini_value("launcher.cfg", "gb_bios"); g_gb_green = ini_value("launcher.cfg", "gb_colours") == "green";   /* T99z85 */
    { static const char* kK[4] = {"rom_gc", "rom_gba", "rom_gbc", "rom_gb"}; for (int i = 0; i < 4; i++) g_rom_dir[i] = ini_value("launcher.cfg", kK[i]); }   /* T99z88 */
    g_cfg_mtime = file_mtime("launcher.cfg");
}
/* T99z70: the menu's own keys are written, every other line (gba_bios=, gba_roms= from GameCube_Menu_tools.ps1) is kept.  It wrote
 * only view= and card_b= before, which would have dropped the tool's keys. */
void save_cfg() {
    std::vector<std::string> keep;
    if (FILE* f = fopen("launcher.cfg", "rb")) { char line[1400];
        while (fgets(line, sizeof line, f)) { std::string l = line; while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (l.empty() || !l.compare(0, 5, "view=") || !l.compare(0, 7, "card_b=") || !l.compare(0, 9, "gba_cart=") || !l.compare(0, 5, "disc=")
                || !l.compare(0, 7, "layout=") || !l.compare(0, 10, "grid_cols=") || !l.compare(0, 10, "multidisc=") || !l.compare(0, 13, "gbp_autoload=")
                || !l.compare(0, 11, "gb_colours=")) continue; keep.push_back(l); }
        fclose(f); }
    if (FILE* f = fopen("launcher.cfg", "wb")) {
        fprintf(f, "view=%s\ncard_b=%s\n", g_view == VIEW_BOX2D ? "box2d" : g_view == VIEW_BOX3D ? "box3d" : "disc", g_card_b_path.c_str());
        if (!g_cart_dir.empty()) fprintf(f, "gba_cart=%s\n", g_cart_dir.c_str());
        if (!g_last_disc.empty()) fprintf(f, "disc=%s\n", g_last_disc.c_str());   /* T99z82 */
        fprintf(f, "layout=%s\ngrid_cols=%d\nmultidisc=%s\ngbp_autoload=%d\n", g_layout == LAYOUT_GRID ? "grid" : "carousel", g_grid_cols, g_md_once ? "once" : "each", g_gbp_autoload ? 1 : 0);   /* T99z83 */
        if (g_gb_green) fprintf(f, "gb_colours=green\n");   /* T99z85 */
        for (const std::string& l : keep) fprintf(f, "%s\n", l.c_str());
        fclose(f); }
    g_cfg_mtime = file_mtime("launcher.cfg");
}

/* T99z65: a picture read from disk (RGBA).  Reading is kept apart from making the texture, so the reading can be done away
 * from the frame (gc2pc_artstream below) */
struct Img { int w = 0, h = 0; std::vector<uint8_t> px; };
ImTextureID tex_of(const Img& m) { return m.w > 0 && m.h > 0 ? aurora_imgui_add_texture((uint32_t)m.w, (uint32_t)m.h, m.px.data()) : 0; }
bool read_banner(const std::string& game_dir, Img& out) {   /* opening.bnr: 96x32 RGB5A3 (4x4 tiles) at 0x20 */
    FILE* f = fopen((game_dir + "/files/opening.bnr").c_str(), "rb"); if (!f) return false;
    std::vector<uint8_t> b(0x20 + 96 * 32 * 2); const size_t n = fread(b.data(), 1, b.size(), f); fclose(f);
    if (n < b.size() || memcmp(b.data(), "BNR", 3)) return false;
    std::vector<uint8_t>& rgba = out.px; rgba.assign(96 * 32 * 4, 0); out.w = 96; out.h = 32; size_t i = 0x20;
    for (int ty = 0; ty < 32; ty += 4) for (int tx = 0; tx < 96; tx += 4) for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++, i += 2) {
        const uint16_t v = (uint16_t)(b[i] << 8 | b[i + 1]); uint8_t* o = &rgba[((ty + y) * 96 + tx + x) * 4];
        if (v & 0x8000) { o[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); o[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; }
        else { o[0] = (uint8_t)(((v >> 8) & 15) * 17); o[1] = (uint8_t)(((v >> 4) & 15) * 17); o[2] = (uint8_t)((v & 15) * 17); o[3] = (uint8_t)(((v >> 12) & 7) * 255 / 7); }
    }
    return true;
}
bool read_png(const std::string& path, Img& out) {
    SDL_Surface* s0 = SDL_LoadPNG(path.c_str()); if (!s0) return false;
    SDL_Surface* c = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_RGBA32); SDL_DestroySurface(s0); if (!c) return false;
    out.w = c->w; out.h = c->h; out.px.resize((size_t)c->w * c->h * 4);
    for (int y = 0; y < c->h; y++) memcpy(&out.px[(size_t)y * c->w * 4], (const uint8_t*)c->pixels + (size_t)y * c->pitch, (size_t)c->w * 4);
    SDL_DestroySurface(c); return out.w > 0 && out.h > 0;
}
ImTextureID g_games_label = 0;   /* the "Games" lettering for the middle of the cube */
void make_games_label() {
    std::vector<uint8_t> rgba(200 * 32 * 4); size_t i = 0;
    for (int ty = 0; ty < 32; ty += 8) for (int tx = 0; tx < 200; tx += 8) for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x += 2, i++) {
        const uint8_t b = kGamesTitle[i];
        for (int k = 0; k < 2; k++) { const uint8_t v = (uint8_t)(((k ? b : b >> 4) & 15) * 17); uint8_t* o = &rgba[((ty + y) * 200 + tx + x + k) * 4]; o[0] = o[1] = o[2] = 255; o[3] = v; }
    }
    g_games_label = aurora_imgui_add_texture(200, 32, rgba.data());
}
/* T99z59: where things are.  The menu lives in the gc2pc folder itself (Ports\ holds the games, GameCube_Menu_tools.ps1 sits
 * next to the exe); a menu inside Ports\<folder> (T99z58) still works: then its neighbours are the games. */
std::filesystem::path games_dir() {
    namespace fs = std::filesystem; std::error_code ec; const fs::path here = fs::current_path(ec);
    return fs::is_directory(here / "Ports", ec) ? here / "Ports" : here.parent_path();
}
std::filesystem::path gc2pc_root() {
    namespace fs = std::filesystem; std::error_code ec; const fs::path here = fs::current_path(ec);
    return fs::exists(here / "GameCube_Menu_tools.ps1", ec) ? here : here.parent_path().parent_path();
}
/* a "key": "value" string from a small JSON file (port.json) */
std::string json_value(const std::string& path, const char* key) {
    FILE* f = fopen(path.c_str(), "rb"); if (!f) return "";
    std::string t; char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) t.append(buf, n); fclose(f);
    const std::string k = std::string("\"") + key + "\""; size_t i = t.find(k); if (i == std::string::npos) return "";
    i = t.find(':', i + k.size()); if (i == std::string::npos) return ""; i = t.find('"', i); if (i == std::string::npos) return "";
    std::string v; for (size_t j = i + 1; j < t.size() && t[j] != '"'; j++) { if (t[j] == '\\' && j + 1 < t.size()) { j++; v += t[j] == 'n' ? '\n' : t[j]; } else v += t[j]; }
    return v;
}
/* the converted games: the folders next to the launcher's (Ports\<game>), each with port.json and its exe (or <name>.ini with
 * game_dir= and the exe).  Name = the folder's name; art in <folder>\art; banner = the disc's opening.bnr, else banner.png */
std::string g_inserted_dir;   /* the game whose disc is in the drive (kept across a new scan) */
/* T99z65: one converted game as read from disk, its pictures not yet textures: banner, disc, 2D box, 3D box */
struct Found { Game g; Img img[4]; };
ImTextureID& pic_slot(Game& g, int k) { return k == 0 ? g.banner : k == 1 ? g.disc : k == 2 ? g.box2d : g.box3d; }
std::vector<Found> find_games() {   /* touches no textures and no launcher state: safe away from the frame */
    std::vector<Found> out;
    namespace fs = std::filesystem; std::error_code ec;
    const fs::path self = fs::current_path(ec);
    for (const auto& d : fs::directory_iterator(games_dir(), ec)) {
        if (!d.is_directory(ec) || d.path() == self) continue;
        std::string gd; fs::path exe;
        const std::string pj = (d.path() / "port.json").string(), pexe = json_value(pj, "exe");
        for (const auto& f : fs::directory_iterator(d.path(), ec)) {
            if (f.path().extension() != ".ini") continue;
            const std::string v = ini_value(f.path().string(), "game_dir"); if (v.empty()) continue;
            gd = v; exe = f.path(); exe.replace_extension(".exe"); if (!fs::exists(exe, ec)) exe.replace_extension(""); break;
        }
        if (!pexe.empty()) exe = d.path() / pexe;
        if (gd.empty() || exe.empty() || !fs::exists(exe, ec)) continue;
        if (fs::exists(fs::path(gd) / "sys" / "gc2pc_empty_drive", ec)) continue;   /* another launcher */
        Found x; Game& g = x.g; g.exe = exe.string(); g.dir = d.path().string(); g.game_dir = gd; g.title = d.path().filename().string();
        g.id = json_value(pj, "id");
        { FILE* b = fopen((gd + "/sys/boot.bin").c_str(), "rb"); char t[8] = {0};   /* T99z83: also the disc number */
          if (b) { if (fread(t, 1, 7, b) == 7) { if (g.id.empty()) g.id.assign(t, 6); g.disc_no = (unsigned char)t[6]; } fclose(b); } }
        if (!read_banner(gd, x.img[0])) read_png((d.path() / "banner.png").string(), x.img[0]);
        const fs::path art = d.path() / "art";
        if (!read_png((art / "disc.png").string(), x.img[1])) read_png((d.path() / "disc.png").string(), x.img[1]);
        if (read_png((art / "cover2d.png").string(), x.img[2])) g.box2d_aspect = (float)x.img[2].w / (float)x.img[2].h;
        if (read_png((art / "cover3d.png").string(), x.img[3])) g.box3d_aspect = (float)x.img[3].w / (float)x.img[3].h;
        out.push_back(std::move(x));
    }
    std::sort(out.begin(), out.end(), [](const Found& a, const Found& b) { return a.g.title < b.g.title; });
    return out;
}
/* T99z70: the Game Boy library (gc2pc\GBA\<game>\gba.json): name, game code, converted yet; pictures box2d, box3d, cartridge */
std::filesystem::path gba_dir() { return gc2pc_root() / "GBA"; }
/* T99z85: the BIOS file the Player gets for a cartridge: the Game Boy Advance BIOS (gba_bios=); for a Game Boy Color game the Game
 * Boy Color BIOS (gbc_bios=), as the real Game Boy Player; for an original Game Boy game the same, or the Game Boy BIOS (gb_bios=)
 * with "Original green".  Not chosen yet: the file of the right size in BIOS\GBC (2304 bytes) or BIOS\GB (256 bytes) next to gc2pc. */
std::string bios_in(const char* sub, uintmax_t size) {
    namespace fs = std::filesystem; std::error_code ec;
    for (const auto& f : fs::directory_iterator(gc2pc_root().parent_path() / "BIOS" / sub, ec))
        if (f.is_regular_file(ec) && f.file_size(ec) == size) return f.path().string();
    return std::string();
}
std::string bios_for(int sys) {
    if (sys == 0) return g_gba_bios;
    if (sys == 2 && g_gb_green) { const std::string b = g_gb_bios.empty() ? bios_in("GB", 256) : g_gb_bios; if (!b.empty()) return b; }
    return g_gbc_bios.empty() ? bios_in("GBC", 2304) : g_gbc_bios;
}
bool json_true(const std::string& path, const char* key) {
    FILE* f = fopen(path.c_str(), "rb"); if (!f) return false;
    std::string t; char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) t.append(buf, n); fclose(f);
    size_t i = t.find(std::string("\"") + key + "\""); if (i == std::string::npos) return false;
    i = t.find(':', i); if (i == std::string::npos) return false; i++; while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) i++;
    return !t.compare(i, 4, "true");
}
struct FoundCart { Cart c; Img img[4]; };
ImTextureID& cart_slot(Cart& c, int k) { return k == 0 ? c.box2d : k == 1 ? c.box3d : k == 2 ? c.cart : c.logo; }
std::vector<FoundCart> find_carts() {   /* like find_games: no textures, no launcher state */
    std::vector<FoundCart> out; if (!gbacarts_on()) return out;
    namespace fs = std::filesystem; std::error_code ec;
    for (const auto& d : fs::directory_iterator(gba_dir(), ec)) {
        if (!d.is_directory(ec)) continue;
        const std::string pj = (d.path() / "gba.json").string(); if (!fs::exists(pj, ec)) continue;
        FoundCart x; Cart& c = x.c; c.dir = d.path().string();
        c.title = json_value(pj, "title"); if (c.title.empty()) c.title = d.path().filename().string();
        c.code = json_value(pj, "code"); c.converted = json_true(pj, "converted");
        { const std::string sy = json_value(pj, "system"); c.sys = sy == "GBC" ? 1 : sy == "GB" ? 2 : 0; }   /* T99z85 */
        const fs::path art = d.path() / "art";
        if (read_png((art / "cover2d.png").string(), x.img[0])) c.box2d_aspect = (float)x.img[0].w / (float)x.img[0].h;
        if (read_png((art / "cover3d.png").string(), x.img[1])) c.box3d_aspect = (float)x.img[1].w / (float)x.img[1].h;
        if (read_png((art / "cart.png").string(), x.img[2])) c.cart_aspect = (float)x.img[2].w / (float)x.img[2].h;
        if (read_png((art / "logo.png").string(), x.img[3])) c.logo_aspect = (float)x.img[3].w / (float)x.img[3].h;   /* T99z71 */
        out.push_back(std::move(x));
    }
    std::sort(out.begin(), out.end(), [](const FoundCart& a, const FoundCart& b) { return a.c.title < b.c.title; });
    return out;
}
/* the pictures still to become textures (T99z65: a few each frame, the ones near the cursor first; T99z70: cart = a Game Boy game's) */
struct PendingPic { int game, k; Img img; bool cart = false; };
std::vector<PendingPic> g_pending_pics;
void install_games(std::vector<Found>& found, bool textures_now) {
    const std::string sel_dir = g_sel >= 0 && g_sel < (int)g_games.size() ? g_games[(size_t)g_sel].dir : std::string();
    g_scanned = true; g_games.clear(); g_inserted = -1;
    g_pending_pics.erase(std::remove_if(g_pending_pics.begin(), g_pending_pics.end(), [](const PendingPic& p) { return !p.cart; }), g_pending_pics.end());
    for (size_t i = 0; i < found.size(); i++) {
        g_games.push_back(found[i].g);
        for (int k = 0; k < 4; k++) {
            if (!found[i].img[k].w) continue;
            if (textures_now) pic_slot(g_games.back(), k) = tex_of(found[i].img[k]);
            else g_pending_pics.push_back(PendingPic{(int)i, k, std::move(found[i].img[k]), false});
        }
    }
    for (size_t i = 0; i < g_games.size(); i++) {
        if (!g_inserted_dir.empty() && g_games[i].dir == g_inserted_dir) g_inserted = (int)i;
        if (!sel_dir.empty() && g_games[i].dir == sel_dir) g_sel = (int)i;   /* the cursor stays on its game */
    }
    if (g_sel >= (int)g_games.size()) g_sel = 0;
    fprintf(stderr, "[launcher] T99z58: %zu converted games found (%s)\n", g_games.size(), games_dir().string().c_str());
}
void install_carts(std::vector<FoundCart>& found, bool textures_now) {   /* T99z70 */
    const std::string sel_dir = g_csel >= 0 && g_csel < (int)g_carts.size() ? g_carts[(size_t)g_csel].dir : std::string();
    g_carts_scanned = true; g_carts.clear();
    g_pending_pics.erase(std::remove_if(g_pending_pics.begin(), g_pending_pics.end(), [](const PendingPic& p) { return p.cart; }), g_pending_pics.end());
    for (size_t i = 0; i < found.size(); i++) {
        g_carts.push_back(found[i].c);
        for (int k = 0; k < 4; k++) {
            if (!found[i].img[k].w) continue;
            if (textures_now) cart_slot(g_carts.back(), k) = tex_of(found[i].img[k]);
            else g_pending_pics.push_back(PendingPic{(int)i, k, std::move(found[i].img[k]), true});
        }
    }
    for (size_t i = 0; i < g_carts.size(); i++) if (!sel_dir.empty() && g_carts[i].dir == sel_dir) g_csel = (int)i;
    if (g_csel >= (int)g_carts.size()) g_csel = 0;
    if (gbacarts_on()) fprintf(stderr, "[launcher] T99z70: %zu Game Boy games in the library (%s)\n", g_carts.size(), gba_dir().string().c_str());
}
void scan_games() { std::vector<Found> f = find_games(); install_games(f, true); std::vector<FoundCart> c = find_carts(); install_carts(c, true); }   /* all at once, in the frame (GC2PC_NO_ARTSTREAM=1) */
/* what scan_games reads, cheaply: the folders and the times of their port.json / art (a conversion or an art download changes it) */
long long dir_signature(const std::filesystem::path& root, const char* json);
long long games_signature() { return dir_signature(games_dir(), "port.json") * 131 + (gbacarts_on() ? dir_signature(gba_dir(), "gba.json") : 0); }   /* T99z70: + the Game Boy library */
long long dir_signature(const std::filesystem::path& root, const char* json) {
    namespace fs = std::filesystem; std::error_code ec; long long sig = 0;
    for (const auto& d : fs::directory_iterator(root, ec)) {
        if (!d.is_directory(ec)) continue;
        sig = sig * 31 + (long long)std::hash<std::string>()(d.path().filename().string());
        for (const char* n : {json, "art"}) { const auto t = fs::last_write_time(d.path() / n, ec); if (!ec) sig += (long long)t.time_since_epoch().count(); }
        const auto ta = fs::last_write_time(d.path() / "art", ec);
        if (!ec) for (const auto& f : fs::directory_iterator(d.path() / "art", ec)) { const auto t = fs::last_write_time(f.path(), ec); if (!ec) sig += (long long)t.time_since_epoch().count() / 7; }
        (void)ta;
    }
    return sig;
}
/* T99z65 gc2pc_artstream: the converted games and their pictures are read on a thread of their own from the menu's first
 * frame, and the textures are made a few each frame (at most ~3 ms of it).  Opening the Games page read every game's folder,
 * banner and three pictures right in the frame: with 97 games that held the menu still for 7 s (Windows file opens), longer
 * the earlier A was pressed.  The thread also looks for a conversion or an art download every 2 s (that was in the frame too)
 * and reads the games again then.  GC2PC_NO_ARTSTREAM=1: everything in the frame when the page opens, as before. */
bool artstream_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_ARTSTREAM") == NULL; return v != 0; }
struct ArtStream { std::mutex mu; std::vector<Found> out; std::vector<FoundCart> carts; bool ready = false; };
ArtStream* g_as = nullptr;   /* never freed: the thread runs until the process ends */
void artstream_thread() {
    long long last = 0; bool first = true;
    for (;;) {
        const long long sig = games_signature();
        if (first || sig != last) {
            first = false; last = sig;
            const uint64_t t0 = SDL_GetTicksNS();
            std::vector<Found> f = find_games();
            std::vector<FoundCart> c = find_carts();   /* T99z70 */
            fprintf(stderr, "[launcher] T99z65: games read away from the frame in %.0f ms\n", (double)(SDL_GetTicksNS() - t0) * 1e-6);
            std::lock_guard<std::mutex> l(g_as->mu); g_as->out = std::move(f); g_as->carts = std::move(c); g_as->ready = true;
        }
        SDL_Delay(2000);
    }
}
void upload_some_pics() {
    if (g_pending_pics.empty()) return;
    const uint64_t t0 = SDL_GetTicksNS();
    for (int pass = 0; pass < 2; pass++)   /* the games around the cursor first, then the rest */
        for (size_t j = 0; j < g_pending_pics.size();) {
            PendingPic& p = g_pending_pics[j];
            if (pass == 0 && std::abs(p.game - (p.cart ? g_csel : g_sel)) > 4) { j++; continue; }
            if (p.cart) { if (p.game >= 0 && p.game < (int)g_carts.size()) cart_slot(g_carts[(size_t)p.game], p.k) = tex_of(p.img); }
            else if (p.game >= 0 && p.game < (int)g_games.size()) pic_slot(g_games[(size_t)p.game], p.k) = tex_of(p.img);
            g_pending_pics.erase(g_pending_pics.begin() + (std::ptrdiff_t)j);
            if (SDL_GetTicksNS() - t0 > 3000000ull) return;
        }
}
/* T99z62 gc2pc_handoff (win_restart.cpp): the game opens where the menu's window is, the menu's black screen stays on top
 * until the game has drawn its first frames, then the menu closes and the game comes to the front: no window closing and
 * another opening.  Returns only when the game could not be started.  GC2PC_NO_HANDOFF=1: the menu closes at once (T99z58). */
void sram_poll_fwd();
bool start_game(const Game& g) {
    fprintf(stderr, "[launcher] T99z58: starting %s (%s)\n", g.title.c_str(), g.exe.c_str());
    if (lastdisc_on()) { const std::string leaf = std::filesystem::path(g.dir).filename().string();   /* T99z82: the disc that was played stays in the drive */
                         if (leaf != g_last_disc) { g_last_disc = leaf; save_cfg(); } }
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_HANDOFF") != NULL;
    SDL_Window* w = aurora_get_window();
    unsigned self = 0; SDL_Environment* env = nullptr;
    /* a game converted before T99z62 does not answer: it is started the old way (the menu closes at once) */
    bool knows = false;
    if (!off && w) { if (FILE* f = fopen(g.exe.c_str(), "rb")) { static const char k[] = "gc2pc-handoff-v1"; std::vector<char> buf(1 << 20); size_t keep = 0, nr;
        while (!knows && (nr = fread(buf.data() + keep, 1, buf.size() - keep, f)) > 0) { const size_t have = keep + nr;
            knows = std::search(buf.begin(), buf.begin() + (long)have, k, k + sizeof k - 1) != buf.begin() + (long)have;
            keep = std::min(have, sizeof k); memmove(buf.data(), buf.data() + have - keep, keep); }
        fclose(f); }
      if (!knows) fprintf(stderr, "[launcher] T99z62: %s was converted before the handoff: the menu closes as it starts\n", g.title.c_str()); }
    if (!off && w && knows) {
        void* hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
        self = (unsigned)gc2pc_handoff_prepare(hwnd);
        env = self ? SDL_CreateEnvironment(true) : nullptr;
        if (env) {
            int x = 0, y = 0, ww = 0, hh = 0; SDL_GetWindowPosition(w, &x, &y); SDL_GetWindowSize(w, &ww, &hh);
            char v[160]; snprintf(v, sizeof v, "%u,%d,%d,%d,%d,%d", self, x, y, ww, hh, (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) ? 1 : 0);
            SDL_SetEnvironmentVariable(env, "GC2PC_HANDOFF", v, true);
        }
    }
    /* T99z70: the Game Boy Player gets the cartridge in its slot and the GBA BIOS file */
    if (gbacarts_on() && is_player(g) && !g_cart_dir.empty()) {
        if (!env) env = SDL_CreateEnvironment(true);
        const int ci = cart_in(); const std::string bios = bios_for(ci >= 0 ? g_carts[(size_t)ci].sys : 0);   /* T99z85: by the cartridge's system */
        if (env) { SDL_SetEnvironmentVariable(env, "GC2PC_GBA_CART", g_cart_dir.c_str(), true);
                   if (!bios.empty()) SDL_SetEnvironmentVariable(env, "GC2PC_GBA_BIOS", bios.c_str(), true);
                   fprintf(stderr, "[launcher] T99z70: the Game Boy Player starts with the cartridge %s\n", g_cart_dir.c_str()); }
    }
    SDL_PropertiesID pr = SDL_CreateProperties();
    const char* args[] = {g.exe.c_str(), nullptr};
    SDL_SetPointerProperty(pr, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(pr, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, g.dir.c_str());
    SDL_SetBooleanProperty(pr, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    if (env) SDL_SetPointerProperty(pr, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
    SDL_Process* proc = SDL_CreateProcessWithProperties(pr);
    SDL_DestroyProperties(pr); if (env) SDL_DestroyEnvironment(env);
    if (!proc) { fprintf(stderr, "[launcher] T99z58: could not start it: %s\n", SDL_GetError()); return false; }
    const unsigned child = (unsigned)SDL_GetNumberProperty(SDL_GetProcessProperties(proc), SDL_PROP_PROCESS_PID_NUMBER, 0);
    SDL_DestroyProcess(proc);
    sram_poll_fwd(); fflush(nullptr);
    if (self) {
        const int ok = gc2pc_handoff_wait(20000, child);
        fprintf(stderr, "[launcher] T99z62: %s\n", ok ? "the game has drawn its first frames: the menu hands over" : "no word from the game: the menu closes");
        fflush(nullptr);
    }
    std::_Exit(0);   /* as a GameCube leaves its menu for the game */
}
/* a Launcher Settings action: GameCube_Menu_tools.ps1 -Action <a> in the gc2pc folder */
bool g_art_dirty = false;
void run_tool(const char* action) {
    namespace fs = std::filesystem; std::error_code ec;
    const fs::path root = gc2pc_root(); (void)ec;
    const std::string script = (root / "GameCube_Menu_tools.ps1").string(), rs = root.string();
    fprintf(stderr, "[launcher] T99z58: Launcher Settings: %s (%s)\n", action, script.c_str());
    const char* args[] = {"powershell", "-NoProfile", "-WindowStyle", "Hidden", "-ExecutionPolicy", "Bypass", "-File", script.c_str(), "-Action", action, nullptr};
    SDL_PropertiesID pr = SDL_CreateProperties();
    SDL_SetPointerProperty(pr, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(pr, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, rs.c_str());
    SDL_SetBooleanProperty(pr, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* p = SDL_CreateProcessWithProperties(pr); SDL_DestroyProperties(pr);
    if (!p) fprintf(stderr, "[launcher] T99z58: could not run it: %s\n", SDL_GetError()); else SDL_DestroyProcess(p);
    SDL_Window* w = aurora_get_window();   /* the tool's windows come to the front */
    if (w && (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN)) SDL_SetWindowFullscreen(w, false);
}

/* ---------------------------------------------------------------- drawing */
enum Page { PAGE_NONE = 0, PAGE_GAMES = 1, PAGE_SETTINGS = 2, PAGE_CARD = 3, PAGE_GBA = 4, PAGE_GBASET = 5, PAGE_UIOPT = 6, PAGE_ROMS = 7, PAGE_PADS = 8, PAGE_PADCAL = 9, PAGE_PADLIGHT = 10, PAGE_CARDINS = 11 };   /* T99z99: "insert the new card into" */   /* T99z97: Controllers */   /* T99z88: ROM folders */   /* T99z83: UI options */   /* T99z70: the Game Boy page, its settings */
int g_page = PAGE_NONE, g_card_back = PAGE_NONE;
uint16_t g_btn_prev = 0, g_btn_edge = 0;   /* buttons the launcher keeps from the BIOS (edges = newly pressed) */

const ImU32 kGreen = IM_COL32(40, 170, 110, 255), kGrey = IM_COL32(200, 200, 210, 255), kRed = IM_COL32(200, 50, 70, 255);
ImFont* font() { return ImGui::GetFont(); }
float ui_scale() { return ImGui::GetIO().DisplaySize.y / 480.f; }
void text_at(ImDrawList* dl, float size, ImVec2 p, ImU32 col, const char* t, float align = 0.f) {   /* align 0 left, 0.5 centre */
    const ImVec2 sz = font()->CalcTextSizeA(size, FLT_MAX, 0.f, t);
    dl->AddText(font(), size, ImVec2(p.x - sz.x * align, p.y), col, t);
}
/* a GameCube-style round button with its letter, then what it does; returns the x after it */
/* T99z59: the buttons as they look on a GameCube controller.  A, B and Start are round; X and Y are the light grey
 * kidney-shaped buttons that curve around A (X on its right, concave side towards A; Y above it, concave side down). */
void bean(ImDrawList* dl, ImVec2 c, float len, float thick, bool upright, ImU32 fill, ImU32 edge) {
    /* an arc of thick round dots: radius R around a point on the concave side */
    const float R = len * 0.7f, half = 0.5f * len / R;   /* half the arc's angle */
    const ImVec2 o = upright ? ImVec2(c.x - R, c.y) : ImVec2(c.x, c.y + R);
    const float mid = upright ? 0.f : -1.5707963f;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k <= 16; k++) {
            const float a = mid - half + 2.f * half * (float)k / 16.f;
            const ImVec2 p(o.x + cosf(a) * R, o.y + sinf(a) * R);
            if (pass == 0) dl->AddCircleFilled(p, thick * 0.5f + 1.2f, edge, 20); else dl->AddCircleFilled(p, thick * 0.5f, fill, 20);
        }
}
float button_hint(ImDrawList* dl, float x, float y, const char* letter, ImU32 col, const char* what) {
    const float s = ui_scale(), r = 9.f * s, fs = 15.f * s;
    const ImVec2 c(x + r, y + r);
    if (letter[0] == 'X' || letter[0] == 'Y') {   /* light grey kidney, dark letter */
        bean(dl, c, 2.1f * r, 1.25f * r, letter[0] == 'X', IM_COL32(205, 205, 212, 255), IM_COL32(90, 90, 100, 255));
        text_at(dl, fs * 0.8f, ImVec2(c.x, c.y - fs * 0.42f), IM_COL32(55, 55, 65, 255), letter, 0.5f);
    } else {
        dl->AddCircleFilled(c, r, col, 24);
        dl->AddCircle(c, r, IM_COL32(255, 255, 255, 120), 24, 1.f);
        text_at(dl, fs * 0.85f, ImVec2(c.x, c.y - fs * 0.45f), IM_COL32(255, 255, 255, 255), letter, 0.5f);
    }
    text_at(dl, fs, ImVec2(x + 2 * r + 6 * s, y + r - fs * 0.55f), IM_COL32(235, 235, 245, 255), what);
    return x + 2 * r + 12 * s + font()->CalcTextSizeA(fs, FLT_MAX, 0.f, what).x + 14 * s;
}
/* T99z70: the width button_hint takes, to centre a row of hints; and one line of text in several colours, centred */
float hint_w(const char* what) { const float s = ui_scale(); return 18.f * s + 12 * s + font()->CalcTextSizeA(15.f * s, FLT_MAX, 0.f, what).x + 14 * s; }
void text_parts(ImDrawList* dl, float size, float cx, float y, std::initializer_list<std::pair<std::string, ImU32>> parts) {
    float w = 0.f; for (const auto& p : parts) w += font()->CalcTextSizeA(size, FLT_MAX, 0.f, p.first.c_str()).x;
    float x = cx - w * 0.5f;
    for (const auto& p : parts) { text_at(dl, size, ImVec2(x, y), p.second, p.first.c_str()); x += font()->CalcTextSizeA(size, FLT_MAX, 0.f, p.first.c_str()).x; }
}
ImVec2 rot(ImVec2 c, float ang, float x, float y) { const float cs = cosf(ang), sn = sinf(ang); return ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs); }
void draw_disc(ImDrawList* dl, const Game& g, ImVec2 c, float r, float ang, float alpha) {
    const ImU32 white = IM_COL32(255, 255, 255, (int)(255 * alpha));
    if (g.disc) { dl->AddImageQuad(g.disc, rot(c, ang, -r, -r), rot(c, ang, r, -r), rot(c, ang, r, r), rot(c, ang, -r, r), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), white); return; }
    const int a8 = (int)(255 * alpha);
    dl->AddCircleFilled(c, r, IM_COL32(170, 172, 182, a8), 64);
    for (int k = 0; k < 6; k++) dl->AddCircle(c, r * (0.55f + 0.075f * k), IM_COL32(205, 208, 220, a8 / 3), 64, 1.f);
    for (int k = 0; k < 3; k++) { const float t = ang + k * 2.094f;
        dl->AddTriangleFilled(c, ImVec2(c.x + cosf(t) * r, c.y + sinf(t) * r), ImVec2(c.x + cosf(t + 0.22f) * r, c.y + sinf(t + 0.22f) * r), IM_COL32(240, 242, 255, a8 / 4)); }
    dl->AddCircle(c, r, IM_COL32(90, 90, 110, a8), 64, 1.5f);
    if (g.banner) { const float hw = 0.62f * r, hh = hw / 3.f, oy = -0.47f * r;
        dl->AddImageQuad(g.banner, rot(c, ang, -hw, oy - hh), rot(c, ang, hw, oy - hh), rot(c, ang, hw, oy + hh), rot(c, ang, -hw, oy + hh), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), white); }
    dl->AddCircleFilled(c, r * 0.24f, IM_COL32(120, 122, 135, a8), 48);
    dl->AddCircleFilled(c, r * 0.11f, IM_COL32(12, 10, 24, a8), 32);
}
/* a GameCube case seen from the front: the 2D cover, or a dark case with the banner when there is no cover art */
void draw_box2d(ImDrawList* dl, const Game& g, ImVec2 c, float h, float alpha) {
    const float w = h * (g.box2d ? g.box2d_aspect : 0.72f);
    const ImVec2 lo(c.x - w * 0.5f, c.y - h * 0.5f), hi(c.x + w * 0.5f, c.y + h * 0.5f);
    const int a8 = (int)(255 * alpha);
    if (g.box2d) { dl->AddImage(g.box2d, lo, hi, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, a8)); dl->AddRect(lo, hi, IM_COL32(0, 0, 0, a8), 0.f, 0, 1.f); return; }
    dl->AddRectFilled(lo, hi, IM_COL32(40, 36, 70, a8), 3.f);
    dl->AddRectFilled(lo, ImVec2(hi.x, lo.y + h * 0.1f), IM_COL32(90, 80, 160, a8), 3.f);
    if (g.banner) { const float bw = w * 0.85f; dl->AddImage(g.banner, ImVec2(c.x - bw * 0.5f, c.y - bw / 6.f), ImVec2(c.x + bw * 0.5f, c.y + bw / 6.f), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, a8)); }
    dl->AddRect(lo, hi, IM_COL32(150, 140, 220, a8), 3.f, 0, 1.5f);
}
/* the case in 3D: the game's own 3D art, or the 2D cover drawn as the front of a case turned by yaw, with its spine */
void draw_box3d(ImDrawList* dl, const Game& g, ImVec2 c, float h, float yaw, float alpha, float depth = 0.11f) {
    const int a8 = (int)(255 * alpha); const ImU32 white = IM_COL32(255, 255, 255, a8);
    if (g.box3d) { const float w = h * g.box3d_aspect; dl->AddImage(g.box3d, ImVec2(c.x - w * 0.5f, c.y - h * 0.5f), ImVec2(c.x + w * 0.5f, c.y + h * 0.5f), ImVec2(0, 0), ImVec2(1, 1), white); return; }
    const float w = h * (g.box2d ? g.box2d_aspect : 0.72f), d = h * depth;   /* width, depth (spine) */
    const float cs = cosf(yaw), sn = sinf(yaw), f = 2.6f * h;              /* simple perspective: x' = x * f / (f + z) */
    auto proj = [&](float x, float y, float z) { const float X = x * cs + z * sn, Z = -x * sn + z * cs; const float k = f / (f + Z); return ImVec2(c.x + X * k, c.y + y * k); };
    const ImVec2 fl0 = proj(-w / 2, -h / 2, -d / 2), fr0 = proj(w / 2, -h / 2, -d / 2), fr1 = proj(w / 2, h / 2, -d / 2), fl1 = proj(-w / 2, h / 2, -d / 2);
    const ImVec2 bl0 = proj(-w / 2, -h / 2, d / 2), bl1 = proj(-w / 2, h / 2, d / 2);
    dl->AddQuadFilled(bl0, fl0, fl1, bl1, IM_COL32(30, 28, 50, a8));                     /* the spine (left side) */
    if (g.box2d) dl->AddImageQuad(g.box2d, fl0, fr0, fr1, fl1, ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), white);
    else { dl->AddQuadFilled(fl0, fr0, fr1, fl1, IM_COL32(40, 36, 70, a8));
        if (g.banner) { const ImVec2 m0 = proj(-w * 0.42f, -w * 0.14f, -d / 2), m1 = proj(w * 0.42f, -w * 0.14f, -d / 2), m2 = proj(w * 0.42f, w * 0.14f, -d / 2), m3 = proj(-w * 0.42f, w * 0.14f, -d / 2);
            dl->AddImageQuad(g.banner, m0, m1, m2, m3, ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), white); } }
    dl->AddQuad(fl0, fr0, fr1, fl1, IM_COL32(0, 0, 0, a8), 1.f);
}
/* T99z70: a Game Boy game as a cartridge (its picture, or a grey cartridge with the front of the box on its label), a box seen from
 * the front, or a box in 3D (cardboard boxes are deeper than GameCube cases) */
Game cart_as_game(const Cart& c) { Game g; g.box2d = c.box2d; g.box3d = c.box3d; g.box2d_aspect = c.box2d_aspect; g.box3d_aspect = c.box3d_aspect; g.title = c.title; return g; }
void draw_cart(ImDrawList* dl, const Cart& k, ImVec2 c, float r, float alpha) {
    const int a8 = (int)(255 * alpha); const ImU32 white = IM_COL32(255, 255, 255, a8);
    const float w = 2.f * r, h = w / (k.cart ? k.cart_aspect : 1.63f);
    const ImVec2 lo(c.x - w * 0.5f, c.y - h * 0.5f), hi(c.x + w * 0.5f, c.y + h * 0.5f);
    if (k.cart) { dl->AddImage(k.cart, lo, hi, ImVec2(0, 0), ImVec2(1, 1), white); return; }
    if (k.sys != 0) {   /* T99z85: a Game Boy (grey) or Game Boy Color (black) cartridge: upright, one corner cut, the label on top */
        const float H = 2.f * r * 0.78f, W = H * 0.88f, q = W * 0.13f;
        const ImVec2 a(c.x - W * 0.5f, c.y - H * 0.5f), b(c.x + W * 0.5f, c.y + H * 0.5f);
        const bool col = k.sys == 1;
        const ImU32 body = col ? IM_COL32(44, 44, 52, a8) : IM_COL32(168, 168, 174, a8), edge = col ? IM_COL32(16, 16, 22, a8) : IM_COL32(96, 96, 104, a8);
        const ImU32 ridge = col ? IM_COL32(30, 30, 38, a8) : IM_COL32(140, 140, 148, a8);
        const ImVec2 pts[5] = {a, ImVec2(b.x - q, a.y), ImVec2(b.x, a.y + q), b, ImVec2(a.x, b.y)};
        dl->AddConvexPolyFilled(pts, 5, body); dl->AddPolyline(pts, 5, edge, ImDrawFlags_Closed, 1.5f);
        const ImVec2 l0(a.x + W * 0.1f, a.y + H * 0.1f), l1(b.x - W * 0.1f, a.y + H * 0.66f);   /* the label */
        dl->AddRectFilled(ImVec2(l0.x - W * 0.025f, l0.y - W * 0.025f), ImVec2(l1.x + W * 0.025f, l1.y + W * 0.025f), ridge, W * 0.03f);
        dl->AddRectFilled(l0, l1, IM_COL32(24, 22, 40, a8), W * 0.02f);
        if (k.logo) {
            const float lw = (l1.x - l0.x) * 0.86f, lh = (l1.y - l0.y) * 0.8f;
            float w2 = lw, h2 = lw / k.logo_aspect; if (h2 > lh) { h2 = lh; w2 = lh * k.logo_aspect; }
            const ImVec2 m((l0.x + l1.x) * 0.5f, (l0.y + l1.y) * 0.5f);
            dl->AddImage(k.logo, ImVec2(m.x - w2 * 0.5f, m.y - h2 * 0.5f), ImVec2(m.x + w2 * 0.5f, m.y + h2 * 0.5f), ImVec2(0, 0), ImVec2(1, 1), white);
        } else if (k.box2d) {   /* no logo: the front of the box, fitted in the label */
            const float lw = (l1.x - l0.x) * 0.94f, lh = (l1.y - l0.y) * 0.94f;
            float w2 = lw, h2 = lw / k.box2d_aspect; if (h2 > lh) { h2 = lh; w2 = lh * k.box2d_aspect; }
            const ImVec2 m((l0.x + l1.x) * 0.5f, (l0.y + l1.y) * 0.5f);
            dl->AddImage(k.box2d, ImVec2(m.x - w2 * 0.5f, m.y - h2 * 0.5f), ImVec2(m.x + w2 * 0.5f, m.y + h2 * 0.5f), ImVec2(0, 0), ImVec2(1, 1), white);
        } else {
            dl->PushClipRect(l0, l1, true);
            text_at(dl, (l1.y - l0.y) * 0.14f, ImVec2(c.x, (l0.y + l1.y) * 0.5f - (l1.y - l0.y) * 0.07f), white, k.title.c_str(), 0.5f);
            dl->PopClipRect();
        }
        const float ay = a.y + H * 0.74f;   /* the arrow, then the grip lines */
        dl->AddTriangleFilled(ImVec2(c.x, ay), ImVec2(c.x - W * 0.06f, ay + W * 0.07f), ImVec2(c.x + W * 0.06f, ay + W * 0.07f), ridge);
        for (int i = 0; i < 4; i++) { const float y = a.y + H * (0.86f + 0.03f * i); dl->AddLine(ImVec2(a.x + W * 0.2f, y), ImVec2(b.x - W * 0.2f, y), ridge, 1.5f); }
        return;
    }
    const float rr = h * 0.07f;
    dl->AddRectFilled(ImVec2(lo.x, lo.y + h * 0.06f), hi, IM_COL32(150, 152, 162, a8), rr);                       /* body */
    dl->AddRectFilled(ImVec2(lo.x + w * 0.04f, lo.y), ImVec2(hi.x - w * 0.04f, lo.y + h * 0.2f), IM_COL32(128, 130, 142, a8), rr);   /* grip ridge on top */
    for (int i = 1; i < 4; i++) dl->AddLine(ImVec2(lo.x + w * 0.1f, lo.y + h * 0.05f * i), ImVec2(hi.x - w * 0.1f, lo.y + h * 0.05f * i), IM_COL32(110, 112, 124, a8), 1.f);
    dl->AddRectFilled(ImVec2(lo.x + w * 0.15f, hi.y - h * 0.05f), ImVec2(hi.x - w * 0.15f, hi.y + h * 0.02f), IM_COL32(140, 142, 152, a8), rr * 0.5f);   /* the end that goes in */
    const ImVec2 l0(lo.x + w * 0.09f, lo.y + h * 0.25f), l1(hi.x - w * 0.09f, hi.y - h * 0.1f);                      /* the label */
    dl->AddRectFilled(l0, l1, IM_COL32(24, 22, 40, a8), rr * 0.5f);
    if (k.logo) {   /* T99z71: the game's logo on the label (not the box art), fitted inside it */
        const float lw = (l1.x - l0.x) * 0.86f, lh = (l1.y - l0.y) * 0.8f;
        float w2 = lw, h2 = lw / k.logo_aspect; if (h2 > lh) { h2 = lh; w2 = lh * k.logo_aspect; }
        const ImVec2 m((l0.x + l1.x) * 0.5f, (l0.y + l1.y) * 0.5f);
        dl->AddImage(k.logo, ImVec2(m.x - w2 * 0.5f, m.y - h2 * 0.5f), ImVec2(m.x + w2 * 0.5f, m.y + h2 * 0.5f), ImVec2(0, 0), ImVec2(1, 1), white);
    } else {
        dl->PushClipRect(l0, l1, true);
        text_at(dl, (l1.y - l0.y) * 0.22f, ImVec2(c.x, (l0.y + l1.y) * 0.5f - (l1.y - l0.y) * 0.12f), white, k.title.c_str(), 0.5f);
        dl->PopClipRect();
    }
    dl->AddRect(ImVec2(lo.x, lo.y + h * 0.06f), hi, IM_COL32(60, 60, 72, a8), rr, 0, 1.5f);
}
void draw_cart_view(ImDrawList* dl, const Cart& k, ImVec2 c, float r, bool chosen, float d, float alpha) {
    if (g_view == VIEW_DISC) { draw_cart(dl, k, c, r, alpha); return; }
    const Game g = cart_as_game(k);
    if (g_view == VIEW_BOX2D) { draw_box2d(dl, g, c, r * 2.f, alpha); if (!k.box2d) text_at(dl, r * 0.16f, ImVec2(c.x, c.y - r * 0.1f), IM_COL32(255, 255, 255, (int)(255 * alpha)), k.title.c_str(), 0.5f); }
    else draw_box3d(dl, g, c, r * 2.f, chosen ? -0.35f : (d < 0 ? 0.7f : -0.7f), alpha, 0.2f);
}
void page_background(ImDrawList* dl, const char* title) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ds, IM_COL32(30, 22, 70, 255), IM_COL32(30, 22, 70, 255), IM_COL32(8, 6, 20, 255), IM_COL32(8, 6, 20, 255));
    for (float y = 0; y < ds.y; y += 24 * s) dl->AddLine(ImVec2(0, y), ImVec2(ds.x, y), IM_COL32(120, 100, 220, 18));
    for (float x = 0; x < ds.x; x += 24 * s) dl->AddLine(ImVec2(x, 0), ImVec2(x, ds.y), IM_COL32(120, 100, 220, 18));
    if (title && !strcmp(title, "Games") && !g_games_label) make_games_label();
    if (title && !strcmp(title, "Games") && g_games_label) dl->AddImage(g_games_label, ImVec2(ds.x * 0.5f - 100 * s * 1.3f, 26 * s), ImVec2(ds.x * 0.5f + 100 * s * 1.3f, 26 * s + 32 * s * 1.3f));
    else if (title) text_at(dl, 30.f * s, ImVec2(ds.x * 0.5f, 26 * s), IM_COL32(255, 255, 255, 255), title, 0.5f);
}

/* ---------------------------------------------------------------- the disc drive */
int g_leave_game = -1; uint64_t g_leave_t0 = 0;   /* Start: the screen fades to black, then the game starts */
std::string g_swap_dir; unsigned g_swap_frame = 0;   /* T99z63: the disc that goes in once the old one is out */
/* the disc of game i goes into the drive (T99z70: a function, so the Game Boy page can put the Player's disc in too) */
void insert_game(int i) {
    if (i < 0 || i >= (int)g_games.size() || g_inserted == i) return;
    /* T99z63 gc2pc_discswap: a disc already in the drive comes out first and the new one goes in a second later, as when
     * the lid is opened on a GameCube.  The new disc went straight in before: the menu never saw the old one leave, kept
     * its name and banner on Game Play, and the launcher's "the boot ROM did not load the disc" fallback then started the
     * new game from Game Play without the Press START screen.  GC2PC_NO_DISCSWAP=1: straight in, as before. */
    static int swap_off = -1; if (swap_off < 0) swap_off = getenv("GC2PC_NO_DISCSWAP") != NULL;
    const bool swap = !swap_off && g_inserted >= 0 && !hle_dvd_empty();
    g_inserted = i; g_inserted_dir = g_games[(size_t)i].dir; g_insert_frame = g_frame;
    if (swap) { hle_launcher_insert(""); g_swap_dir = g_games[(size_t)i].game_dir; g_swap_frame = g_frame + 60;
                fprintf(stderr, "[launcher] T99z63: the disc in the drive comes out; %s goes in a second later\n", g_games[(size_t)i].title.c_str()); }
    else { g_swap_dir.clear(); hle_launcher_insert(g_games[(size_t)i].game_dir.c_str()); }
    fprintf(stderr, "[launcher] T99z58: %s inserted: Game Play on the menu starts it\n", g_games[(size_t)i].title.c_str());
    if (lastdisc_on()) { const std::string leaf = std::filesystem::path(g_games[(size_t)i].dir).filename().string();   /* T99z82: kept for the next start */
                         if (leaf != g_last_disc) { g_last_disc = leaf; save_cfg(); } }
}
/* T99z82 gc2pc_lastdisc: once the BIOS has finished starting and the games are known, the last disc goes back into the drive */
void lastdisc_frame() {
    static bool done = false;
    if (done || !lastdisc_on() || !g_bios_ready || !g_scanned || g_leave_game >= 0) return;
    done = true;
    if (g_last_disc.empty() || g_inserted >= 0) return;
    for (size_t i = 0; i < g_games.size(); i++)
        if (std::filesystem::path(g_games[i].dir).filename().string() == g_last_disc) {
            fprintf(stderr, "[launcher] T99z82: the last disc is still in the drive: %s\n", g_games[i].title.c_str());
            g_sel = (int)i; insert_game((int)i); return; }
    fprintf(stderr, "[launcher] T99z82: the last disc (%s) is no longer installed: the drive is empty\n", g_last_disc.c_str());
    g_last_disc.clear(); save_cfg();
}
/* T99z85 gc2pc_gbpakmenu: started by the Game Boy Player's Change Game Pak (GC2PC_MENU_OPEN=gbalist): once the BIOS is ready the
 * Game Boy list opens (the list of the cartridge that was in), and choosing a game (A or Start) starts the Player with it at once.
 * B goes to the Games list as usual (and the quick start ends).  GC2PC_NO_GBPAKMENU=1: the menu starts as usual. */
bool g_pak_mode = false;
void pakmenu_frame() {
    static bool done = false;
    if (done || !g_bios_ready || !g_scanned || g_leave_game >= 0 || !gbacarts_on()) return;
    done = true;
    const char* v = getenv("GC2PC_MENU_OPEN");
    if (!v || strcmp(v, "gbalist") || getenv("GC2PC_NO_GBPAKMENU")) return;
    if (!g_carts_scanned) { std::vector<FoundCart> c = find_carts(); install_carts(c, true); }
    const int ci = cart_in();
    g_gbsys = gbclists_on() && ci >= 0 ? g_carts[(size_t)ci].sys : 0;
    if (ci >= 0) g_csel = ci;
    g_page = PAGE_GBA; g_pak_mode = true;
    fprintf(stderr, "[launcher] T99z85: Change Game Pak: the %s list; choosing a game starts the Game Boy Player\n", gb_sys_name(g_gbsys));
}
/* ---------------------------------------------------------------- T99z83 gc2pc_uiopt: the lists' shared parts
 * Multi-disc games: when listed once (UI options), a game's later discs (same game ID, higher disc number) are not shown; its
 * first disc stands for the set (A puts Disc 1 in; the game asks for Disc 2 itself, as on a GameCube).  Two copies with the same
 * disc number (two versions) are both shown. */
bool disc_hidden(int i) {
    if (!g_md_once) return false;
    const Game& g = g_games[(size_t)i]; if (g.id.size() != 6) return false;
    for (const Game& h : g_games) if (h.id == g.id && h.disc_no < g.disc_no) return true;
    return false;
}
std::vector<int> discs_of(int i) {   /* the set's discs, one per disc number, in order (game i for its own number) */
    std::vector<int> v; const Game& g = g_games[(size_t)i];
    if (g.id.size() != 6) { v.push_back(i); return v; }
    for (size_t j = 0; j < g_games.size(); j++) {
        const Game& h = g_games[j]; if (h.id != g.id) continue;
        bool dup = false; for (int k : v) dup |= g_games[(size_t)k].disc_no == h.disc_no;
        if (h.disc_no == g.disc_no && (int)j != i) continue;
        if (!dup) v.push_back((int)j);
    }
    std::sort(v.begin(), v.end(), [](int a, int b) { return g_games[(size_t)a].disc_no < g_games[(size_t)b].disc_no; });
    return v;
}
std::vector<int> visible_games() { std::vector<int> v; for (int i = 0; i < (int)g_games.size(); i++) if (!disc_hidden(i)) v.push_back(i); return v; }
std::string list_title(int i) {   /* listed once: "Tiger Woods PGA Tour 2005 (Disc 1)" shows as "Tiger Woods PGA Tour 2005" */
    std::string t = g_games[(size_t)i].title;
    if (!g_md_once || discs_of(i).size() < 2) return t;
    for (int d = 1; d <= 4; d++) for (const char* f : {" (Disc %d)", " - Disc %d", " Disc %d"}) {
        char k[24]; snprintf(k, sizeof k, f, d); const size_t p = t.find(k); if (p != std::string::npos) { t.erase(p, strlen(k)); return t; } }
    return t;
}
bool set_in_drive(int i) { for (int k : discs_of(i)) if (k == g_inserted) return true; return false; }
/* L / R: the first game of the previous / next letter (the lists are sorted by name; anything not a letter counts as "#") */
char letter_of(const std::string& t) { for (char c : t) if (isalnum((unsigned char)c)) return isalpha((unsigned char)c) ? (char)toupper((unsigned char)c) : '#'; return '#'; }
int letter_jump(const std::vector<std::string>& t, int cur, int dir) {
    const int n = (int)t.size(); if (n < 2 || cur < 0 || cur >= n) return cur;
    const char now = letter_of(t[(size_t)cur]);
    if (dir > 0) { for (int k = 1; k < n; k++) { const int j = (cur + k) % n; if (letter_of(t[(size_t)j]) != now) return j; } return cur; }
    int j = -1; for (int k = 1; k < n; k++) { const int q = (cur - k + n) % n; if (letter_of(t[(size_t)q]) != now) { j = q; break; } }
    if (j < 0) return cur;
    const char prev = letter_of(t[(size_t)j]);
    for (int k = 0; k < n; k++) { const int q = (j - 1 + n) % n; if (q == cur || letter_of(t[(size_t)q]) != prev) break; j = q; }
    return j;
}
char g_flash_letter = 0; uint64_t g_flash_t0 = 0;   /* the letter jumped to, shown big for a moment */
void letter_flash(ImDrawList* dl) {
    if (!g_flash_letter) return;
    const float t = (float)(SDL_GetTicksNS() - g_flash_t0) * 1e-9f; if (t > 0.7f) { g_flash_letter = 0; return; }
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale(); const int a = (int)(220 * std::min(1.f, (0.7f - t) / 0.25f));
    const char str[2] = {g_flash_letter, 0};
    dl->AddRectFilled(ImVec2(ds.x * 0.5f - 46 * s, ds.y * 0.42f - 50 * s), ImVec2(ds.x * 0.5f + 46 * s, ds.y * 0.42f + 50 * s), IM_COL32(20, 14, 50, a), 14 * s);
    text_at(dl, 78 * s, ImVec2(ds.x * 0.5f, ds.y * 0.42f - 42 * s), IM_COL32(255, 255, 255, a), str, 0.5f);
}
/* list movement for both layouts: carousel (left/up back, right/down on) or grid (left/right by one, up/down by a row) */
int list_move(uint16_t e, int cur, int n) {
    if (n <= 0) return 0;
    if (g_layout == LAYOUT_GRID) {
        const int c = g_grid_cols;
        if (e & 0x0001) cur = (cur + n - 1) % n;
        if (e & 0x0002) cur = (cur + 1) % n;
        if ((e & 0x0008) && cur - c >= 0) cur -= c;
        if ((e & 0x0004) && cur + c < n) cur += c; else if ((e & 0x0004) && cur / c < (n - 1) / c) cur = n - 1;
        return cur;
    }
    if (e & (0x0008 | 0x0001)) cur = (cur + n - 1) % n;
    if (e & (0x0004 | 0x0002)) cur = (cur + 1) % n;
    return cur;
}
/* the list drawn as a carousel or a grid: draw(p, centre, r, chosen, d, alpha) for each entry on screen (r = a disc's radius; a box
 * is 2r tall); returns the chosen entry's place, and where its name goes (title_y) */
struct ListState { float pos = 0.f, row = 0.f; };
void draw_list(ImDrawList* dl, ListState& ls, int n, int cur, float dt, bool cart, float& title_y,
               const std::function<void(int, ImVec2, float, bool, float, float)>& draw, ImVec2& cur_c, float& cur_r) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float slot_y = ds.y - 86.f * s;
    cur_c = ImVec2(0, 0); cur_r = 0.f;
    if (g_layout != LAYOUT_GRID) {
        const ImVec2 mid(ds.x * 0.5f, ds.y * 0.42f);
        const float R = ds.y * 0.22f, gap = R * (g_view == VIEW_DISC ? (cart ? 2.25f : 1.7f) : (cart ? 1.55f : 1.45f));
        ls.pos += ((float)cur - ls.pos) * std::min(1.f, dt * 10.f);
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < n; i++) {
                const float d = (float)i - ls.pos; if (fabsf(d) > (ds.x * 0.5f) / gap + 1.f) continue;
                const bool chosen = i == cur; if ((pass == 1) != chosen) continue;
                const float k = std::max(0.f, 1.f - fabsf(d) * 0.3f);
                const ImVec2 c(mid.x + d * gap, mid.y); const float r = R * (0.62f + 0.38f * k);
                if (chosen) { cur_c = c; cur_r = r; }
                draw(i, c, r, chosen, d, chosen ? 1.f : 0.35f + 0.45f * k);
            }
        title_y = mid.y + R * 1.22f;
        return;
    }
    const int cols = g_grid_cols;
    const float x0 = ds.x * 0.06f, x1 = ds.x * 0.94f, y0 = 78.f * s, y1 = slot_y - 70.f * s;
    const float cell = (x1 - x0) / (float)cols;
    /* boxes fit their cell's width (GameCube cases 0.71 wide, Game Boy boxes about square) and at least two rows fit */
    const float tall = g_view == VIEW_DISC ? (cart ? 0.62f : 1.f) : 1.f;   /* a disc is 2r tall, a cartridge 2r / 1.63, a box 2r */
    const float r = std::min(g_view == VIEW_DISC ? cell * (cart ? 0.42f : 0.40f) : cell * 0.44f / (cart ? 1.f : 0.72f), (y1 - y0 - 32.f * s) / (4.4f * tall));
    const float rowh = r * 2.f * tall + 18.f * s;
    const int rows_vis = std::max(1, (int)((y1 - y0) / rowh)), crow = cur / cols;
    float want = ls.row; if ((float)crow < want) want = (float)crow; if ((float)crow > want + (float)rows_vis - 1.f) want = (float)(crow - rows_vis + 1);
    ls.row += (want - ls.row) * std::min(1.f, dt * 12.f); if (fabsf(want - ls.row) < 0.002f) ls.row = want;
    dl->PushClipRect(ImVec2(0, y0 - 8.f * s), ImVec2(ds.x, y1 + 8.f * s), true);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) {
            const int row = i / cols, col = i % cols;
            const float y = y0 + ((float)row - ls.row) * rowh + rowh * 0.5f; if (y < y0 - rowh || y > y1 + rowh) continue;
            const bool chosen = i == cur; if ((pass == 1) != chosen) continue;
            const ImVec2 c(x0 + cell * ((float)col + 0.5f), y);
            if (chosen) {
                const float hw = cell * 0.5f - 3.f * s, hh = rowh * 0.5f - 2.f * s;
                dl->AddRectFilled(ImVec2(c.x - hw, c.y - hh), ImVec2(c.x + hw, c.y + hh), IM_COL32(120, 100, 220, 90), 8.f * s);
                dl->AddRect(ImVec2(c.x - hw, c.y - hh), ImVec2(c.x + hw, c.y + hh), IM_COL32(190, 175, 255, 200), 8.f * s, 0, 2.f * s);
                cur_c = c; cur_r = r * 1.05f;
            }
            draw(i, c, chosen ? r * 1.05f : r, chosen, 0.f, chosen ? 1.f : 0.72f);
        }
    dl->PopClipRect();
    if (n > rows_vis * cols) {   /* where in the list: a thin bar on the right */
        const int rows = (n + cols - 1) / cols; const float h = (y1 - y0) * (float)rows_vis / (float)rows, top = y0 + (y1 - y0) * ls.row / (float)rows;
        dl->AddRectFilled(ImVec2(ds.x * 0.975f, top), ImVec2(ds.x * 0.975f + 4.f * s, top + h), IM_COL32(170, 160, 240, 160), 2.f * s);
    }
    title_y = y1 + 6.f * s;
}

/* ---------------------------------------------------------------- T99z83 gc2pc_caseopen: X on a game shown as a box
 * The case comes to the middle and opens like a book: the front cover swings to the left around the spine.  Inside: the booklet
 * tabs on the cover's inside (no manual yet), the push-button hub with the disc on the right, the memory card slot under it.  A
 * two-disc game's case has a tray hinged at the spine: Disc 1 on its front, Disc 2 on its back; left / right turns it.  The case
 * is drawn here (no pictures of real cases): the disc is the game's disc picture, the cover its 2D box art.  GC2PC_NO_CASEOPEN=1:
 * X does nothing on the Games list. */
bool caseopen_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_CASEOPEN") == NULL; return v != 0; }
struct CaseAnim { int game = -1; float t = 0.f, tray = 0.f; bool closing = false; int tray_want = 0; ImVec2 from_c; float from_h = 0.f; };
CaseAnim g_case;
void draw_case(ImDrawList* dl) {
    if (g_case.game < 0 || g_case.game >= (int)g_games.size()) return;
    const Game& g = g_games[(size_t)g_case.game];
    const std::vector<int> discs = discs_of(g_case.game);
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    auto smooth = [](float x) { x = std::max(0.f, std::min(1.f, x)); return x * x * (3.f - 2.f * x); };
    const float grow = smooth(g_case.t / 0.3f), open = smooth((g_case.t - 0.3f) / 0.7f), flip = smooth(g_case.tray);
    dl->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(4, 2, 12, (int)(215 * grow)));
    const float H = ds.y * 0.70f, W = H * 0.71f;                          /* a GameCube case is 135 x 190 mm */
    const float h = g_case.from_h + (H - g_case.from_h) * grow, w = h * 0.71f;
    const ImVec2 mid(ds.x * 0.5f, ds.y * 0.46f);
    const ImVec2 c(g_case.from_c.x + (mid.x - g_case.from_c.x) * grow, g_case.from_c.y + (mid.y - g_case.from_c.y) * grow);
    const float xs = c.x - w * 0.5f + w * 0.5f * open;                   /* the spine: from the closed case's left edge to the middle */
    const float f = 2.6f * h; (void)W;
    /* a point on a panel hinged at the spine: u 0..1 from the spine, v -0.5..0.5 top to bottom, ang 0 = lying to the right */
    auto P = [&](float ang, float u, float v, float lift) { const float X = w * u * cosf(ang), Z = -w * u * sinf(ang) - lift * h; const float k = f / (f + Z);
        return ImVec2(c.x + (xs + X - c.x) * k, c.y + v * h * k); };
    const ImU32 plastic = IM_COL32(46, 46, 54, 255), rim = IM_COL32(78, 78, 90, 255), dark = IM_COL32(26, 26, 32, 255);
    auto quad = [&](float ang, float u0, float v0, float u1, float v1, float lift, ImU32 col) { dl->AddQuadFilled(P(ang, u0, v0, lift), P(ang, u1, v0, lift), P(ang, u1, v1, lift), P(ang, u0, v1, lift), col); };
    auto ring = [&](float ang, float cu, float cv, float rad, float lift, ImU32 col, bool fill, float th) {   /* a circle on the panel (rad in case widths) */
        ImVec2 pts[48]; for (int k = 0; k < 48; k++) { const float a = 6.2831853f * (float)k / 48.f; pts[k] = P(ang, cu + rad * cosf(a), cv + rad * sinf(a) * w / h, lift); }
        if (fill) dl->AddConvexPolyFilled(pts, 48, col); else dl->AddPolyline(pts, 48, col, ImDrawFlags_Closed, th); };
    auto disc_on = [&](float ang, float cu, float cv, int gi, float lift, bool mirror) {   /* a disc picture on the panel (8 cm disc: 0.296 case widths) */
        const float rad = 0.296f, rv = rad * w / h; const Game& dg = g_games[(size_t)gi];
        ring(ang, cu, cv, rad * 1.04f, lift * 0.5f, dark, true, 0.f);
        const float ua = mirror ? cu + rad : cu - rad, ub = mirror ? cu - rad : cu + rad;
        if (dg.disc) dl->AddImageQuad(dg.disc, P(ang, ua, cv - rv, lift), P(ang, ub, cv - rv, lift), P(ang, ub, cv + rv, lift), P(ang, ua, cv + rv, lift), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1));
        else { ring(ang, cu, cv, rad, lift, IM_COL32(176, 178, 190, 255), true, 0.f);
               for (int k = 1; k < 6; k++) ring(ang, cu, cv, rad * (0.5f + 0.09f * (float)k), lift, IM_COL32(210, 212, 225, 90), false, 1.f);
               if (dg.banner) { const float bw = rad * 1.25f, bh = bw * w / h / 3.f;
                   dl->AddImageQuad(dg.banner, P(ang, mirror ? cu + bw / 2 : cu - bw / 2, cv - rv * 0.62f - bh / 2, lift), P(ang, mirror ? cu - bw / 2 : cu + bw / 2, cv - rv * 0.62f - bh / 2, lift),
                                    P(ang, mirror ? cu - bw / 2 : cu + bw / 2, cv - rv * 0.62f + bh / 2, lift), P(ang, mirror ? cu + bw / 2 : cu - bw / 2, cv - rv * 0.62f + bh / 2, lift), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1)); } }
        ring(ang, cu, cv, 0.075f, lift, IM_COL32(60, 60, 70, 230), true, 0.f);                                  /* the push-button hub */
        for (int k = 0; k < 8; k++) { const float a = 0.785f * (float)k; dl->AddLine(P(ang, cu + 0.03f * cosf(a), cv + 0.03f * sinf(a) * w / h, lift), P(ang, cu + 0.07f * cosf(a), cv + 0.07f * sinf(a) * w / h, lift), IM_COL32(110, 110, 125, 255), 1.f); }
        ring(ang, cu, cv, 0.028f, lift, IM_COL32(90, 90, 104, 255), true, 0.f); };
    const float dv = -0.16f;                                               /* the disc sits in the upper part, the card slot below */
    auto base_panel = [&](bool with_disc) {
        quad(0.f, 0.f, -0.5f, 1.f, 0.5f, 0.f, plastic);
        quad(0.f, 0.02f, -0.485f, 0.985f, 0.485f, 0.f, IM_COL32(52, 52, 61, 255));
        ring(0.f, 0.5f, dv, 0.31f, 0.f, IM_COL32(40, 40, 47, 255), true, 0.f);                               /* the disc's hollow */
        quad(0.f, 0.33f, 0.23f, 0.67f, 0.43f, 0.f, dark); quad(0.f, 0.35f, 0.25f, 0.65f, 0.41f, 0.f, IM_COL32(34, 34, 40, 255));   /* memory card slot */
        if (with_disc) disc_on(0.f, 0.5f, dv, discs[0], 0.f, false);
        else ring(0.f, 0.5f, dv, 0.075f, 0.f, IM_COL32(60, 60, 70, 230), true, 0.f); };
    auto cover_panel = [&](float ang) {
        const bool inside = cosf(ang) < 0.f;
        if (!inside) {
            if (g.box2d) dl->AddImageQuad(g.box2d, P(ang, 0, -0.5f, 0), P(ang, 1, -0.5f, 0), P(ang, 1, 0.5f, 0), P(ang, 0, 0.5f, 0), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1));
            else { quad(ang, 0, -0.5f, 1, 0.5f, 0, IM_COL32(40, 36, 70, 255));
                   if (g.banner) dl->AddImageQuad(g.banner, P(ang, 0.08f, -0.06f, 0), P(ang, 0.92f, -0.06f, 0), P(ang, 0.92f, 0.06f, 0), P(ang, 0.08f, 0.06f, 0), ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1)); }
            dl->AddQuad(P(ang, 0, -0.5f, 0), P(ang, 1, -0.5f, 0), P(ang, 1, 0.5f, 0), P(ang, 0, 0.5f, 0), IM_COL32(0, 0, 0, 255), 1.f);
            return;
        }
        quad(ang, 0.f, -0.5f, 1.f, 0.5f, 0.f, plastic);
        quad(ang, 0.015f, -0.485f, 0.98f, 0.485f, 0.f, IM_COL32(52, 52, 61, 255));
        for (float tv : {-0.36f, 0.30f}) { quad(ang, 0.9f, tv, 0.975f, tv + 0.06f, 0.f, rim); quad(ang, 0.94f, tv + 0.01f, 0.975f, tv + 0.05f, 0.f, IM_COL32(98, 98, 112, 255)); }   /* booklet tabs */
    };
    auto tray_panel = [&](float ang) {   /* the two-disc tray: Disc 1 on its front, Disc 2 on its back */
        const bool back = cosf(ang) < 0.f; const float lift = 0.012f;
        quad(ang, 0.01f, -0.47f, 0.97f, 0.47f, lift, IM_COL32(58, 58, 68, 255));
        dl->AddQuad(P(ang, 0.01f, -0.47f, lift), P(ang, 0.97f, -0.47f, lift), P(ang, 0.97f, 0.47f, lift), P(ang, 0.01f, 0.47f, lift), rim, 1.5f);
        disc_on(ang, 0.5f, dv, discs[back && discs.size() > 1 ? 1 : 0], lift, back);
    };
    const float cov = 3.14159265f * open, tr = 3.14159265f * flip;
    const bool two = discs.size() > 1;
    if (open <= 0.f) { cover_panel(0.f); }
    else {
        if (cosf(cov) < 0.f) cover_panel(cov);
        base_panel(!two);
        if (two && open > 0.5f) tray_panel(tr);
        if (cosf(cov) >= 0.f) cover_panel(cov);
    }
    if (open >= 0.999f && !g_case.closing) {
        const float y = ds.y - 40 * s;
        float x = ds.x * 0.5f - (hint_w("Close the case") + (two ? hint_w("Turn the disc tray") : 0.f)) * 0.5f;
        x = button_hint(dl, x, y, "B", kRed, "Close the case");
        if (two) button_hint(dl, x, y, "<>", kGrey, "Turn the disc tray");
        char t[96]; snprintf(t, sizeof t, two ? "%s   (%d discs)" : "%s", list_title(g_case.game).c_str(), (int)discs.size());
        text_at(dl, 18 * s, ImVec2(ds.x * 0.5f, 16 * s), IM_COL32(240, 240, 250, 255), t, 0.5f);
    }
}
/* the case's buttons and time; returns true while it is on screen (the list then takes no buttons) */
bool case_frame(uint16_t e, float dt) {
    if (g_case.game < 0) return false;
    if (!g_case.closing && (e & (0x0200 | 0x0400 | 0x0100))) g_case.closing = true;            /* B, X or A: close it */
    if (!g_case.closing && (e & 0x0001)) g_case.tray_want = 1;                                 /* left: the tray over to the left */
    if (!g_case.closing && (e & 0x0002)) g_case.tray_want = 0;
    if (g_case.closing) g_case.tray_want = 0;
    g_case.tray += ((float)g_case.tray_want - g_case.tray) * std::min(1.f, dt * 7.f);
    if (g_case.closing) { if (g_case.tray < 0.05f) g_case.t -= dt * 1.4f; if (g_case.t <= 0.f) { g_case.game = -1; return false; } }
    else g_case.t = std::min(1.f, g_case.t + dt);
    return true;
}

/* ---------------------------------------------------------------- the Games list
 * T99z62: A starts the chosen disc spinning, then it drops into the disc drive at the bottom of the screen (the game is
 * inserted); the page stays open until B.  Start fades to black and plays the game at once.  Holding a direction keeps scrolling.
 * T99z83: Y the Game Boy list (any time); Z the UI options; L / R the previous / next letter; X opens the case (box art views);
 * carousel or grid; a multi-disc game listed once. */
int g_uiopt_back = PAGE_GAMES;
void games_page() {
    if (!artstream_on() && (!g_scanned || g_art_dirty)) { g_art_dirty = false; scan_games(); }
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    static ListState ls; static float spin = 0.f, speed = 0.f, at = 0.f; static uint64_t last = 0; static int anim = -1;
    const uint64_t now = SDL_GetTicksNS(); const float dt = last ? std::min(0.1f, (float)(now - last) * 1e-9f) : 0.f; last = now;
    const std::vector<int> vis = visible_games(); const int n = (int)vis.size();
    int cur = 0; if (n) { const int want = g_sel >= 0 && g_sel < (int)g_games.size() && disc_hidden(g_sel) ? discs_of(g_sel)[0] : g_sel;
                          for (int p = 0; p < n; p++) if (vis[(size_t)p] == want) { cur = p; break; } g_sel = vis[(size_t)cur]; }
    const bool boxes = g_view != VIEW_DISC;
    const bool case_on = case_frame(e, dt);
    if (!case_on) {
        if (e & 0x0200) { g_page = PAGE_NONE; anim = -1; return; }                       /* B: back to the menu */
        if (n && g_leave_game < 0) {
            cur = list_move(e, cur, n);
            if (e & (0x0040 | 0x0020)) {                                                   /* L / R: previous / next letter */
                std::vector<std::string> t; for (int i : vis) t.push_back(list_title(i));
                cur = letter_jump(t, cur, (e & 0x0020) ? 1 : -1); g_flash_letter = letter_of(t[(size_t)cur]); g_flash_t0 = now; }
            g_sel = vis[(size_t)cur];
            if (e & 0x1000) { g_leave_game = g_sel; g_leave_t0 = now; return; }            /* Start: play now */
            if ((e & 0x0100) && !set_in_drive(g_sel)) { insert_game(g_sel); anim = g_sel; at = 0.f; speed = 0.f; }   /* A: the disc goes into the drive */
            if ((e & 0x0400) && boxes && caseopen_on()) { g_case = CaseAnim(); g_case.game = g_sel; }   /* X: open the case */
        }
        if (gbacarts_on() && g_leave_game < 0 && (e & 0x0800)) { g_page = PAGE_GBA; g_gbsys = 0; anim = -1; return; }   /* Y: the Game Boy list (T99z83: any time; T99z85: the Game Boy Advance list first) */
        if (uiopt_on() && g_leave_game < 0 && (e & 0x0010)) { g_uiopt_back = PAGE_GAMES; g_page = PAGE_UIOPT; return; }   /* Z: UI options */
    }
    { static int lsel = -1; if (lsel != g_sel && getenv("GC2PC_LAUNCHER_WATCH")) fprintf(stderr, "[lwatch] frame %u games page: cursor on %d\n", g_frame, g_sel); lsel = g_sel; }
    const float kSpin = 0.65f, kDrop = 0.75f;
    if (anim >= 0) { at += dt; speed = std::min(16.f, speed + dt * 22.f); spin += speed * dt; if (at > kSpin + kDrop || anim != g_inserted) anim = -1; }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Games");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const ImVec2 mid(ds.x * 0.5f, ds.y * 0.42f);
    const float slot_y = ds.y - 86.f * s, slot_w = ds.y * 0.22f * 2.3f;
    if (!n) text_at(dl, 18 * s, ImVec2(mid.x, mid.y), IM_COL32(230, 230, 240, 255), g_scanned ? "No converted games yet: Launcher Settings (X on the menu) > Convert games" : "Looking for your games...", 0.5f);
    ImVec2 anim_c(0, 0), cur_c(0, 0); float anim_r = 0.f, cur_r = 0.f, title_y = mid.y;
    draw_list(dl, ls, n, cur, dt, false, title_y, [&](int p, ImVec2 c, float r, bool chosen, float d, float a) {
        const int gi = vis[(size_t)p]; const Game& g = g_games[(size_t)gi];
        const bool in_drive = set_in_drive(gi);
        if (in_drive) a *= 0.3f;                                                           /* its disc is in the drive: only its place is left */
        if (gi == anim) { anim_c = c; anim_r = r; }
        if (g_case.game == gi) return;                                                     /* its case is open in the middle */
        if (g_view == VIEW_DISC) { if (!in_drive) draw_disc(dl, g, c, r, 0.f, a); else dl->AddCircle(c, r, IM_COL32(150, 140, 220, 220), 64, 1.5f); }
        else if (g_view == VIEW_BOX2D) draw_box2d(dl, g, c, r * 2.f, a);
        else draw_box3d(dl, g, c, r * 2.f, chosen ? -0.35f : (d < 0 ? 0.7f : d > 0 ? -0.7f : -0.35f), a);
        if (in_drive && anim < 0) text_at(dl, 13 * s, ImVec2(c.x, c.y + r * (g_view == VIEW_DISC ? 1.f : 1.05f) + 2 * s), IM_COL32(120, 230, 160, (int)(255 * std::max(a, 0.6f))), "in the drive", 0.5f);
    }, cur_c, cur_r);
    if (g_case.game >= 0 && g_case.from_h <= 0.f) { g_case.from_c = cur_c; g_case.from_h = cur_r * 2.f; }
    if (n) {
        text_at(dl, 22 * s, ImVec2(mid.x, title_y), IM_COL32(245, 245, 255, 255), list_title(g_sel).c_str(), 0.5f);
        const std::vector<int> set = discs_of(g_sel);
        char cnt[64]; snprintf(cnt, sizeof cnt, g_md_once && set.size() > 1 ? "%d / %d   %s   %d discs" : "%d / %d   %s", cur + 1, n, g_games[(size_t)g_sel].id.c_str(), (int)set.size());
        if (gbacarts_on() && is_player(g_games[(size_t)g_sel])) {   /* T99z70: the cartridge in the Player, on the same line */
            const int ci = cart_in();
            text_parts(dl, 15 * s, mid.x, title_y + 28 * s, {{cnt, IM_COL32(170, 165, 215, 255)},
                {ci >= 0 ? "   Cartridge: " + g_carts[(size_t)ci].title : std::string("   No cartridge"), IM_COL32(150, 220, 240, 255)}});
        } else text_at(dl, 15 * s, ImVec2(mid.x, title_y + 28 * s), IM_COL32(170, 165, 215, 255), cnt, 0.5f);
    }
    /* the disc drive: a slot with the inserted game's name under it */
    dl->AddRectFilled(ImVec2(mid.x - slot_w * 0.5f - 6 * s, slot_y - 7 * s), ImVec2(mid.x + slot_w * 0.5f + 6 * s, slot_y + 9 * s), IM_COL32(60, 54, 100, 255), 8.f * s);
    dl->AddRectFilled(ImVec2(mid.x - slot_w * 0.5f, slot_y - 2 * s), ImVec2(mid.x + slot_w * 0.5f, slot_y + 3 * s), IM_COL32(6, 4, 14, 255), 2.f * s);
    const bool loaded = g_inserted >= 0 && g_inserted < (int)g_games.size() && anim < 0;
    dl->AddCircleFilled(ImVec2(mid.x + slot_w * 0.5f - 2 * s, slot_y + 6 * s), 2.5f * s, loaded ? IM_COL32(90, 240, 140, 255) : IM_COL32(70, 70, 90, 255), 12);
    if (loaded) text_at(dl, 14 * s, ImVec2(mid.x, slot_y + 13 * s), IM_COL32(160, 230, 180, 255), ("In the drive: " + g_games[(size_t)g_inserted].title).c_str(), 0.5f);
    /* the inserted disc: spins up where it is, then drops into the slot */
    if (anim >= 0 && anim < (int)g_games.size() && anim_r > 0.f) {
        const Game& g = g_games[(size_t)anim];
        if (at < kSpin) draw_disc(dl, g, anim_c, anim_r, spin, 1.f);
        else {
            float t = (at - kSpin) / kDrop; if (t > 1.f) t = 1.f; const float ease = t * t;
            const ImVec2 to(mid.x, slot_y + anim_r * 0.9f);
            const ImVec2 c(anim_c.x + (to.x - anim_c.x) * ease, anim_c.y + (to.y - anim_c.y) * ease);
            dl->PushClipRect(ImVec2(0, 0), ImVec2(ds.x, slot_y), true);
            draw_disc(dl, g, c, anim_r * (1.f - 0.12f * ease), spin, 1.f);
            dl->PopClipRect();
        }
    }
    /* the buttons: A / Start / B / Y along the bottom, Z / L R / X at the top right */
    const bool gb = gbacarts_on();
    float x = ds.x * 0.5f - (hint_w("Insert disc") + hint_w("Play now") + hint_w("Back to the menu") + (gb ? hint_w("Game Boy games") : 0.f)) * 0.5f;
    const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Insert disc"); x = button_hint(dl, x, y, "S", kGrey, "Play now"); x = button_hint(dl, x, y, "B", kRed, "Back to the menu");
    if (gb) button_hint(dl, x, y, "Y", kGrey, "Game Boy games");
    if (uiopt_on()) {
        const bool xcase = boxes && caseopen_on();
        float tx = ds.x - (hint_w("Options") + hint_w("Letter") + 16 * s + (xcase ? hint_w("Open case") : 0.f)) - 10 * s; const float ty = 12 * s;
        tx = button_hint(dl, tx, ty, "Z", IM_COL32(110, 80, 200, 255), "Options");
        tx = button_hint(dl, tx, ty, "L", IM_COL32(120, 120, 135, 255), ""); tx -= 22 * s; tx = button_hint(dl, tx, ty, "R", IM_COL32(120, 120, 135, 255), "Letter");
        if (xcase) button_hint(dl, tx, ty, "X", kGrey, "Open case");
    }
    letter_flash(dl);
    draw_case(dl);
}

/* ---------------------------------------------------------------- T99z70: the Game Boy list
 * The Game Boy library as cartridges or boxes.  A puts the chosen cartridge into the Game Boy Player (it slides into the slot at the
 * bottom); T99z83: the Player's disc goes into the drive too only when Launcher Settings > Game Boy games > "Auto-load the Game
 * Boy Player disc" is On.  Start plays at once (with the Player's disc).  B or Y goes back to the Games list; Z the UI options;
 * L / R the previous / next letter; carousel or grid. */
void gba_page() {
    if (!artstream_on() && !g_carts_scanned) { std::vector<FoundCart> c = find_carts(); install_carts(c, true); }
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    const int pi = player_index();
    static ListState ls; static float at = 0.f; static uint64_t last = 0; static int anim = -1;
    const uint64_t now = SDL_GetTicksNS(); const float dt = last ? std::min(0.1f, (float)(now - last) * 1e-9f) : 0.f; last = now;
    /* T99z85: this system's games only (GC2PC_NO_GBCLISTS=1: all of them); cur = the place in that list, g_csel = the library's */
    const bool lists = gbclists_on();
    std::vector<int> vis; for (int i = 0; i < (int)g_carts.size(); i++) if (!lists || g_carts[(size_t)i].sys == g_gbsys) vis.push_back(i);
    const int n = (int)vis.size();
    static int pos[3] = {0, 0, 0}; int& cur = pos[lists ? g_gbsys : 0];
    for (int k = 0; k < n; k++) if (vis[(size_t)k] == g_csel) cur = k;   /* (the cursor's game, also after the library is read again) */
    cur = std::max(0, std::min(n - 1, cur));
    if (e & 0x0200) { g_page = PAGE_GAMES; anim = -1; g_pak_mode = false; return; }                 /* B: back to the games */
    if (e & 0x0800) {                                                                                /* Y: the next list */
        anim = -1; ls = ListState();
        if (!lists || g_gbsys >= 2) { g_page = PAGE_GAMES; g_gbsys = 0; } else g_gbsys++;
        return; }
    if (uiopt_on() && (e & 0x0010)) { g_uiopt_back = PAGE_GBA; g_page = PAGE_UIOPT; return; }   /* Z: UI options */
    if (n) g_csel = vis[(size_t)cur];
    if (n && g_leave_game < 0) {
        cur = list_move(e, cur, n);
        if (e & (0x0040 | 0x0020)) {
            std::vector<std::string> t; for (int i : vis) t.push_back(g_carts[(size_t)i].title);
            cur = letter_jump(t, cur, (e & 0x0020) ? 1 : -1); g_flash_letter = letter_of(t[(size_t)cur]); g_flash_t0 = now; }
        g_csel = vis[(size_t)cur];
        const bool insert = (e & 0x0100) || (e & 0x1000);
        if (insert) {
            if (g_carts[(size_t)g_csel].dir != g_cart_dir) {
                g_cart_dir = g_carts[(size_t)g_csel].dir; save_cfg(); anim = cur; at = 0.f;
                fprintf(stderr, "[launcher] T99z70: %s is in the Game Boy Player\n", g_carts[(size_t)g_csel].title.c_str());
            }
            const bool now_play = (e & 0x1000) || g_pak_mode;   /* T99z85: after Change Game Pak, A plays too */
            if (pi >= 0 && g_inserted != pi && (now_play || g_gbp_autoload)) insert_game(pi);  /* the Player's disc into the drive */
            if (now_play && pi >= 0) { g_leave_game = pi; g_leave_t0 = now; g_pak_mode = false; return; }   /* Start: play now */
        }
    }
    const float kDrop = 0.6f;
    const int in_lib = cart_in(); int in = -1; for (int k = 0; k < n; k++) if (vis[(size_t)k] == in_lib) in = k;   /* places in this list */
    if (anim >= 0) { at += dt; if (at > kDrop || anim != in) anim = -1; }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const std::string head = lists ? std::string(gb_sys_name(g_gbsys)) + " Games" : std::string("Game Boy Games");
    page_background(dl, head.c_str());
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const ImVec2 mid(ds.x * 0.5f, ds.y * 0.42f);
    const float slot_y = ds.y - 86.f * s, slot_w = ds.y * 0.22f * 2.3f;
    if (pi < 0) text_at(dl, 16 * s, ImVec2(mid.x, 66 * s), IM_COL32(240, 200, 120, 255), "The Game Boy Player Start-Up Disc is not converted yet", 0.5f);
    if (!n) { const std::string none = "No " + std::string(lists ? gb_sys_name(g_gbsys) : "Game Boy") + " games yet: Launcher Settings (X on the menu) > Game Boy games";
              text_at(dl, 18 * s, ImVec2(mid.x, mid.y), IM_COL32(230, 230, 240, 255), g_carts_scanned ? none.c_str() : "Looking for your Game Boy games...", 0.5f); }
    ImVec2 anim_c(0, 0), cur_c; float anim_r = 0.f, cur_r = 0.f, title_y = mid.y;
    if (n) draw_list(dl, ls, n, cur, dt, true, title_y, [&](int i, ImVec2 c, float r, bool chosen, float d, float a) {
        if (i == in) a *= 0.3f;
        if (i == anim) { anim_c = c; anim_r = r; return; }
        draw_cart_view(dl, g_carts[(size_t)vis[(size_t)i]], c, r, chosen, d, a);
        if (i == in) text_at(dl, 13 * s, ImVec2(c.x, c.y + r * (g_view == VIEW_DISC ? 0.7f : 1.05f) + 2 * s), IM_COL32(120, 230, 160, (int)(255 * std::max(a, 0.6f))), "in the Game Boy Player", 0.5f);
    }, cur_c, cur_r);
    if (n) {
        const Cart& c = g_carts[(size_t)g_csel];
        text_at(dl, 22 * s, ImVec2(mid.x, title_y), IM_COL32(245, 245, 255, 255), c.title.c_str(), 0.5f);
        char cnt[64]; snprintf(cnt, sizeof cnt, "%d / %d   %s", cur + 1, n, c.code.c_str());
        text_parts(dl, 15 * s, mid.x, title_y + 28 * s, {{cnt, IM_COL32(170, 165, 215, 255)},
            {c.converted ? std::string() : std::string("   Not converted yet"), IM_COL32(240, 200, 120, 255)}});
    }
    /* the Game Boy Player's cartridge slot */
    dl->AddRectFilled(ImVec2(mid.x - slot_w * 0.5f - 6 * s, slot_y - 7 * s), ImVec2(mid.x + slot_w * 0.5f + 6 * s, slot_y + 9 * s), IM_COL32(60, 54, 100, 255), 8.f * s);
    dl->AddRectFilled(ImVec2(mid.x - slot_w * 0.32f, slot_y - 2 * s), ImVec2(mid.x + slot_w * 0.32f, slot_y + 3 * s), IM_COL32(6, 4, 14, 255), 2.f * s);
    if (in_lib >= 0 && anim < 0) text_at(dl, 14 * s, ImVec2(mid.x, slot_y + 13 * s), IM_COL32(160, 230, 180, 255), ("In the Game Boy Player: " + g_carts[(size_t)in_lib].title).c_str(), 0.5f);
    if (anim >= 0 && anim < n && anim_r > 0.f) {   /* the cartridge slides down into the slot */
        float t = at / kDrop; if (t > 1.f) t = 1.f; const float ease = t * t;
        const ImVec2 to(mid.x, slot_y + anim_r * 0.75f);
        const ImVec2 c(anim_c.x + (to.x - anim_c.x) * ease, anim_c.y + (to.y - anim_c.y) * ease);
        dl->PushClipRect(ImVec2(0, 0), ImVec2(ds.x, slot_y), true);
        draw_cart(dl, g_carts[(size_t)vis[(size_t)anim]], c, anim_r * (1.f - 0.3f * ease), 1.f);
        dl->PopClipRect();
    }
    const char* next = !lists || g_gbsys >= 2 ? "GameCube games" : gb_sys_name(g_gbsys + 1);   /* T99z85: where Y goes */
    float x = ds.x * 0.5f - (hint_w("Insert cartridge") + hint_w("Play now") + hint_w("Back to the games") + hint_w(next)) * 0.5f; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Insert cartridge"); x = button_hint(dl, x, y, "S", kGrey, "Play now"); x = button_hint(dl, x, y, "B", kRed, "Back to the games");
    button_hint(dl, x, y, "Y", kGrey, next);
    if (uiopt_on()) {
        float tx = ds.x - (hint_w("Options") + hint_w("Letter") + 16 * s) - 10 * s; const float ty = 12 * s;
        tx = button_hint(dl, tx, ty, "Z", IM_COL32(110, 80, 200, 255), "Options");
        tx = button_hint(dl, tx, ty, "L", IM_COL32(120, 120, 135, 255), ""); tx -= 22 * s; button_hint(dl, tx, ty, "R", IM_COL32(120, 120, 135, 255), "Letter");
    }
    letter_flash(dl);
}

/* ---------------------------------------------------------------- T99z83 gc2pc_uiopt: the UI options (Z on either list) */
void uiopt_page() {
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    enum { R_VIEW, R_LAYOUT, R_COLS, R_MULTI, R_ART, R_BACK, R_N };
    static int sel = 0;
    if (e & (0x0200 | 0x0010)) { g_page = g_uiopt_back; return; }                                 /* B or Z: back to the list */
    if (e & 0x0008) sel = (sel + R_N - 1) % R_N;
    if (e & 0x0004) sel = (sel + 1) % R_N;
    const int step = (e & 0x0001) ? -1 : (e & (0x0002 | 0x0100)) ? 1 : 0;
    if (step) {
        bool changed = true;
        if (sel == R_VIEW) g_view = (g_view + 3 + step) % 3;
        else if (sel == R_LAYOUT) g_layout = 1 - g_layout;
        else if (sel == R_COLS) g_grid_cols = std::max(3, std::min(8, g_grid_cols + step));
        else if (sel == R_MULTI) g_md_once = !g_md_once;
        else changed = false;
        if (changed) save_cfg();
        else if (e & 0x0100) { if (sel == R_ART) run_tool("DownloadArtAll"); else { g_page = g_uiopt_back; return; } }
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "UI Options");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 250 * s, y0 = 96 * s, rh = 38 * s;
    static const char* kView[] = {"Discs", "2D box art", "3D box art"};
    char cols[32]; snprintf(cols, sizeof cols, "%d", g_grid_cols);
    const char* label[R_N] = {"Show games as", "Layout", "Games per row (grid)", "Multi-disc games", "Download game art", "Back"};
    const std::string val[R_N] = {kView[g_view], g_layout == LAYOUT_GRID ? "Grid" : "Carousel", cols, g_md_once ? "Listed once" : "One per disc", "", ""};
    static const char* kHelp[R_N] = {
        "Discs (cartridges for Game Boy games), 2D box art or 3D box art.\nIn box art, X on a game opens its case.",
        "Carousel: one row that scrolls. Grid: rows of games, as many per row as set below.",
        "How many games each row of the grid shows (3 to 8).",
        "Listed once: Disc 1 stands for the whole game (it asks for Disc 2 itself).\nOne per disc: every disc is listed.",
        "Covers, 3D boxes and disc pictures for every GameCube game,\nand box art for every Game Boy game.",
        ""};
    for (int i = 0; i < R_N; i++) {
        const float yy = y0 + (float)i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, yy - 4 * s), ImVec2(x0 + 510 * s, yy + rh - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s);
        const bool dim = i == R_COLS && g_layout != LAYOUT_GRID;
        text_at(dl, 19 * s, ImVec2(x0, yy), dim ? IM_COL32(150, 150, 165, 255) : IM_COL32(240, 240, 250, 255), label[i]);
        if (!val[i].empty()) { const std::string v = "<  " + val[i] + "  >"; text_at(dl, 19 * s, ImVec2(x0 + 500 * s, yy), dim ? IM_COL32(110, 150, 125, 255) : IM_COL32(150, 230, 180, 255), v.c_str(), 1.f); }
    }
    dl->PushClipRect(ImVec2(20 * s, 0), ImVec2(ds.x - 20 * s, ds.y), true);
    text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, y0 + R_N * rh + 10 * s), IM_COL32(180, 175, 220, 255), kHelp[sel], 0.5f);
    dl->PopClipRect();
    float x = ds.x * 0.5f - 200 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose / change"); button_hint(dl, x, y, "B", kRed, "Back");
}

/* ---------------------------------------------------------------- T99z97 gc2pc_pads: Launcher Settings > Controllers
 * Who is player 1-4 (Auto: the controller used last, see platform_aurora.cpp gc2pc_pads), guided stick calibration, the default
 * light colour of PlayStation controllers and each game's own colour.  Kept in controllers.ini (gc2pc folder) and, for a game's
 * colour, in that game's .ini (controller_light).  GC2PC_NO_PADPROFILE=1: no Controllers row. */
struct LightChoice { const char* name; const char* value; };
const LightChoice kLights[] = {{"Off (controller's own)", "off"}, {"Red", "FF0000"}, {"Orange", "FF5000"}, {"Gold", "FFA000"}, {"Yellow", "FFC800"},
    {"Lime", "80FF00"}, {"Green", "00E000"}, {"Teal", "00FF90"}, {"Cyan", "00D0FF"}, {"Sky blue", "0090FF"}, {"Blue", "0030FF"},
    {"GameCube indigo", "8000FF"}, {"Purple", "B000FF"}, {"Violet", "E000FF"}, {"Magenta", "FF00C0"}, {"Pink", "FF2080"}, {"White", "FFFFFF"}};   /* T99z99: more colours */
const int kNLights = (int)(sizeof kLights / sizeof *kLights);
int light_index(const std::string& v) { for (int i = 0; i < kNLights; i++) if (!strcasecmp_ascii(v, kLights[i].value)) return i; return -1; }
std::string light_name(const std::string& v) { const int i = light_index(v); return i >= 0 ? kLights[i].name : ("#" + v); }
/* the connected controllers: index (Aurora's order) and key */
std::vector<std::pair<int, std::string>> pads_connected() { std::vector<std::pair<int, std::string>> r; const int n = gc2pc_pads_count();
    for (int i = 0; i < n; i++) { std::string k = gc2pc_pads_key(i); if (!k.empty()) r.push_back({i, k}); } return r; }
std::string pad_name_of(int i) { SDL_Gamepad* gp = gc2pc_pads_gamepad(i); const char* nm = gp ? SDL_GetGamepadName(gp) : nullptr; return nm ? nm : "Controller"; }
std::string pad_name_key(const std::string& key) {
    for (auto& c : pads_connected()) if (c.second == key) return pad_name_of(c.first);
    const std::string n = gc2pc_pads_name(key); return (n.empty() ? std::string("Controller") : n) + " (not connected)"; }
void row_box(ImDrawList* dl, float x0, float y, float w, float h) { const float s = ui_scale(); dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + w, y + h - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s); }

void pads_page() {
    const int n = 8; static int sel = 0;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = PAGE_SETTINGS; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    const int d = (e & 0x0001) ? -1 : (e & 0x0002) ? 1 : 0;
    const auto con = pads_connected();
    if (sel < 4 && (d || (e & 0x0100))) {   /* Player N: Auto -> None -> each connected controller */
        std::vector<std::string> opts = {"auto", "none"}; for (auto& c : con) opts.push_back(c.second);
        const std::string cur = gc2pc_pads_player(sel); int at = 0; for (int i = 0; i < (int)opts.size(); i++) if (opts[i] == cur) at = i;
        at = (at + (d < 0 ? (int)opts.size() - 1 : 1)) % (int)opts.size();
        gc2pc_pads_set_player(sel, opts[at]);
    } else if (sel == 4 && (e & 0x0100)) { g_page = PAGE_PADCAL; return; }
    else if (sel == 5 && (d || (e & 0x0100))) {
        int i = light_index(gc2pc_pads_light_default()); if (i < 0) i = 0;
        i = (i + (d < 0 ? kNLights - 1 : 1)) % kNLights; gc2pc_pads_set_light_default(kLights[i].value); gc2pc_pads_preview_light(kLights[i].value);
    } else if (sel == 6 && (e & 0x0100)) { g_page = PAGE_PADLIGHT; return; }
    else if (sel == 7 && (e & 0x0100)) { g_page = PAGE_SETTINGS; return; }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Controllers");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 300 * s, y0 = 84 * s, rh = 34.f * s;
    static const char* kHelp[n] = {"Auto: the controller you played with last, else the first one connected. Left / Right: choose.",
        "Player 2. Auto: the next controller by when it was last used.", "Player 3.", "Player 4.",
        "Centre, dead zone and full range of the sticks, for one controller.",
        "The light of PlayStation 4 / 5 controllers in every game that has no colour of its own.",
        "Choose a light colour for each game (Luigi's Mansion green, Kirby Air Ride pink...).", ""};
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) row_box(dl, x0, y, 610 * s, rh);
        std::string label, val;
        if (i < 4) {
            label = "Player " + std::to_string(i + 1);
            const std::string p = gc2pc_pads_player(i);
            if (p == "auto") { const int ix = gc2pc_pads_port_index(i); val = "Auto  (" + (ix >= 0 ? pad_name_of(ix) : std::string(i == 0 ? "keyboard" : "nobody")) + ")"; }
            else if (p == "none") val = "None"; else val = pad_name_key(p);
            val = "<  " + val + "  >";
        } else if (i == 4) label = "Calibrate sticks...";
        else if (i == 5) { label = "Default light colour"; val = "<  " + light_name(gc2pc_pads_light_default()) + "  >"; }
        else if (i == 6) label = "Light colour per game...";
        else label = "Back";
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), label.c_str());
        if (!val.empty()) text_at(dl, 17 * s, ImVec2(x0 + 590 * s, y + 2 * s), IM_COL32(150, 230, 180, 255), val.c_str(), 1.f);
    }
    text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 6 * s), IM_COL32(180, 175, 220, 255), kHelp[sel], 0.5f);
    std::string list = "Connected: "; if (con.empty()) list += "no controllers";
    for (size_t i = 0; i < con.size(); i++) list += (i ? ", " : "") + pad_name_of(con[i].first);
    text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 32 * s), IM_COL32(170, 230, 190, 255), list.c_str(), 0.5f);
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}

/* guided calibration: let go (centre and rest noise, 1.5 s), roll both sticks around their edge (range), A saves */
void padcal_page() {
    static int st = 0, pick = 0; static uint64_t t0 = 0; static double sum[4]; static float lo[4], hi[4], rmin[4], rmax[4]; static int ns = 0;
    static std::string msg; static uint64_t msg_t = 0; static bool prevA = false, prevB = false;
    const auto con = pads_connected();
    uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (con.empty()) { st = 0; if (e & 0x0300) { g_page = PAGE_PADS; return; } }
    if (pick >= (int)con.size()) pick = 0;
    SDL_Gamepad* gp = con.empty() ? nullptr : gc2pc_pads_gamepad(con[(size_t)pick].first);
    bool A = (e & 0x0100) != 0, B = (e & 0x0200) != 0;   /* A / B on the controller being calibrated count too */
    if (gp) { const bool a = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH), b = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST);
        if (a && !prevA) A = true; if (b && !prevB) B = true; prevA = a; prevB = b; }
    float ax[4] = {0, 0, 0, 0};
    if (gp) { static const SDL_GamepadAxis kA[4] = {SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY};
        for (int k = 0; k < 4; k++) ax[k] = (float)SDL_GetGamepadAxis(gp, kA[k]); }
    const uint64_t now = SDL_GetTicks();
    if (st == 0) {
        if (B) { g_page = PAGE_PADS; return; }
        if (!con.empty() && (e & 0x0001)) pick = (pick + (int)con.size() - 1) % (int)con.size();
        if (!con.empty() && (e & 0x0002)) pick = (pick + 1) % (int)con.size();
        if (gp && (e & 0x0800)) { gc2pc_pads_cal_set(con[(size_t)pick].second, pad_name_of(con[(size_t)pick].first).c_str(), nullptr, nullptr); msg = "Calibration removed: the sticks work as before."; msg_t = now; }
        else if (gp && A) { st = 1; t0 = now; ns = 0; for (int k = 0; k < 4; k++) { sum[k] = 0; lo[k] = 1e9f; hi[k] = -1e9f; } }
    } else if (st == 1) {   /* at rest */
        if (B) st = 0;
        else { for (int k = 0; k < 4; k++) { sum[k] += ax[k]; lo[k] = std::min(lo[k], ax[k]); hi[k] = std::max(hi[k], ax[k]); } ns++;
            if (now - t0 >= 1500 && ns > 10) { st = 2; for (int k = 0; k < 4; k++) { rmin[k] = 0; rmax[k] = 0; } } }
    } else if (st == 2) {   /* rolling */
        float c[4]; for (int k = 0; k < 4; k++) c[k] = (float)(sum[k] / ns);
        for (int k = 0; k < 4; k++) { rmin[k] = std::min(rmin[k], ax[k] - c[k]); rmax[k] = std::max(rmax[k], ax[k] - c[k]); }
        if (B) st = 0;
        else if (A) {
            bool ok = true; for (int k = 0; k < 4; k++) if (rmax[k] < 0.35f * 32767.f || -rmin[k] < 0.35f * 32767.f) ok = false;
            if (!ok) { msg = "Roll both sticks all the way to the edge, then press A."; msg_t = now; }
            else {
                float cal[2][7];
                for (int s2 = 0; s2 < 2; s2++) {
                    const int kx = s2 * 2, ky = kx + 1;
                    const float noise = std::max(std::max(hi[kx] - c[kx], c[kx] - lo[kx]), std::max(hi[ky] - c[ky], c[ky] - lo[ky]));
                    const float range = (rmax[kx] - rmin[kx] + rmax[ky] - rmin[ky]) * 0.25f;
                    float dz = (noise * 1.5f + 0.03f * 32767.f) / range; dz = std::min(0.30f, std::max(0.04f, dz));
                    cal[s2][0] = c[kx]; cal[s2][1] = c[ky]; cal[s2][2] = -rmin[kx]; cal[s2][3] = rmax[kx]; cal[s2][4] = -rmin[ky]; cal[s2][5] = rmax[ky]; cal[s2][6] = dz;
                }
                gc2pc_pads_cal_set(con[(size_t)pick].second, pad_name_of(con[(size_t)pick].first).c_str(), cal[0], cal[1]);
                st = 3; t0 = now;
            }
        }
    } else if (st == 3) { if (now - t0 > 1500 || A || B) st = 0; }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Calibrate Sticks");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const std::string who = gp ? pad_name_of(con[(size_t)pick].first) : std::string("No controller connected");
    float tmp[7]; const bool has = gp && gc2pc_pads_cal_get(con[(size_t)pick].second, 0, tmp);
    text_at(dl, 19 * s, ImVec2(ds.x * 0.5f, 74 * s), IM_COL32(150, 230, 180, 255), (st == 0 && con.size() > 1 ? "<  " + who + "  >" : who).c_str(), 0.5f);
    const char* step = st == 0 ? (has ? "Calibrated. A: calibrate again   Y: remove the calibration" : "Not calibrated yet. A: start")
                     : st == 1 ? "Let go of both sticks..." : st == 2 ? "Roll both sticks slowly around their edge, 3 times. Then press A." : "Saved. The games use it from now on.";
    text_at(dl, 18 * s, ImVec2(ds.x * 0.5f, 102 * s), IM_COL32(240, 240, 250, 255), step, 0.5f);
    for (int s2 = 0; s2 < 2; s2++) {   /* the two sticks: their gate, where they are now, and how far they reached */
        const ImVec2 o(ds.x * 0.5f + (s2 ? 130 : -130) * s, 250 * s); const float R = 80 * s;
        dl->AddCircle(o, R, IM_COL32(200, 200, 230, 150), 48, 2.f * s);
        text_at(dl, 15 * s, ImVec2(o.x, o.y + R + 8 * s), IM_COL32(200, 200, 230, 255), s2 ? "C stick" : "Main stick", 0.5f);
        if (st == 2) dl->AddRect(ImVec2(o.x + rmin[s2 * 2] / 32767.f * R, o.y + rmin[s2 * 2 + 1] / 32767.f * R), ImVec2(o.x + rmax[s2 * 2] / 32767.f * R, o.y + rmax[s2 * 2 + 1] / 32767.f * R), IM_COL32(120, 100, 220, 200), 0, 0, 1.5f * s);
        dl->AddCircleFilled(ImVec2(o.x + ax[s2 * 2] / 32767.f * R, o.y + ax[s2 * 2 + 1] / 32767.f * R), 6 * s, IM_COL32(255, 220, 90, 255), 16);
    }
    if (!msg.empty() && now - msg_t < 3000) text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, 370 * s), IM_COL32(255, 200, 150, 255), msg.c_str(), 0.5f);
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, st == 2 ? "Done" : "Start"); button_hint(dl, x, y, "B", kRed, st ? "Cancel" : "Back");
}

/* each game's light colour (its .ini controller_light): Default (Controllers' default colour), Off, or a colour */
void padlight_page() {
    static int sel = 0, top = 0; static std::vector<std::string> vals; static size_t seen = (size_t)-1;
    const int n = (int)g_games.size() + 1;   /* + Back */
    auto ini_of = [](const Game& g) { std::filesystem::path p(g.exe); p.replace_extension(".ini"); return p.string(); };
    if (seen != g_games.size()) { seen = g_games.size(); vals.clear(); for (const Game& g : g_games) { std::string v = ini_value(ini_of(g), "controller_light"); vals.push_back(v.empty() ? "default" : v); } }
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { seen = (size_t)-1; g_page = PAGE_PADS; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    const int d = (e & 0x0001) ? -1 : (e & 0x0002) ? 1 : 0;
    if (sel == n - 1 && (e & 0x0100)) { seen = (size_t)-1; g_page = PAGE_PADS; return; }
    if (sel < n - 1 && (d || (e & 0x0100))) {
        int i = !strcasecmp_ascii(vals[(size_t)sel], "default") ? -1 : light_index(vals[(size_t)sel]);   /* -1 Default, 0.. kLights */
        i = i + 1; i = (i + (d < 0 ? kNLights : 1)) % (kNLights + 1); i -= 1;
        vals[(size_t)sel] = i < 0 ? "default" : kLights[i].value;
        gc2pc_ini_set_file(ini_of(g_games[(size_t)sel]), "controller_light", vals[(size_t)sel]);
        gc2pc_pads_preview_light(i < 0 ? gc2pc_pads_light_default() : std::string(kLights[i].value));
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Light Colour Per Game");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 300 * s, y0 = 80 * s, rh = 30.f * s; const int vis = std::max(3, (int)((ds.y - y0 - 80 * s) / rh));
    if (sel < top) top = sel; if (sel >= top + vis) top = sel - vis + 1;
    for (int r = 0; r < vis && top + r < n; r++) {
        const int i = top + r; const float y = y0 + r * rh;
        if (i == sel) row_box(dl, x0, y, 610 * s, rh);
        if (i == n - 1) { text_at(dl, 18 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), "Back"); continue; }
        text_at(dl, 17 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), g_games[(size_t)i].title.c_str());
        const std::string& v = vals[(size_t)i];
        const std::string shown = !strcasecmp_ascii(v, "default") ? "Default (" + light_name(gc2pc_pads_light_default()) + ")" : light_name(v);
        uint8_t cr, cg, cb; if (gc2pc_pads_parse_rgb(!strcasecmp_ascii(v, "default") ? gc2pc_pads_light_default() : v, cr, cg, cb))
            dl->AddCircleFilled(ImVec2(x0 + 600 * s, y + 10 * s), 7 * s, IM_COL32(cr, cg, cb, 255), 16);
        text_at(dl, 16 * s, ImVec2(x0 + 585 * s, y + 2 * s), IM_COL32(150, 230, 180, 255), ("<  " + shown + "  >").c_str(), 1.f);
    }
    float x = ds.x * 0.5f - 200 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Next colour"); button_hint(dl, x, y, "B", kRed, "Back");
}
/* ---------------------------------------------------------------- the Launcher Settings page */
int g_roms_back = PAGE_SETTINGS;   /* T99z88: the page "ROM folders" goes back to */
void settings_page() {
    struct Item { const char* label; const char* action; const char* help; };
    static const Item kAll[] = {
        {"Convert games...", "Convert", "Choose games in your GameCube games folder and convert them (runs the gc2pc installer)."},
        {"ROM folders...", "@roms", "Choose the games folder of each system: GameCube, Game Boy Advance, Game Boy Color, Game Boy."},   /* T99z88 */
        {"Add game folder...", "AddFolder", "Convert an extracted disc (a folder with sys and files)."},
        {"Add disc image...", "AddImage", "Convert a .iso / .gcm disc image."},
        {"Universal settings...", "Universal", "Settings copied into every converted game (F1 menu defaults)."},
        {"Controllers...", "@pads", "Who is player 1-4, stick calibration, and the light colour of PlayStation controllers."},   /* T99z97 */
        {"RetroAchievements...", "RetroAchievements", "Sign in to RetroAchievements: achievements in the converted games (Casual mode)."},   /* T99z98 */
        {"Texture packs", "TexturePacks", "Open the TexturePacks folder."},
        {"Game Boy games...", "@gba", "Game Boy Advance games for the Game Boy Player."},   /* T99z70 */
        {"Memory cards...", "@card", "Create a memory card, put cards into slot A and slot B (every game uses them), or take them out."},   /* T99z99 */
        {"Back", nullptr, ""}};
    std::vector<Item> kItems;   /* T99z70: without the Game Boy row when GC2PC_NO_GBACARTS=1 */
    for (const Item& it : kAll) if ((gbacarts_on() || !it.action || strcmp(it.action, "@gba")) && (romfolders_on() || !it.action || strcmp(it.action, "@roms"))
        && (pads_page_on() || !it.action || strcmp(it.action, "@pads"))
        && (!getenv("GC2PC_NO_RETROACH") || !it.action || strcmp(it.action, "RetroAchievements"))) kItems.push_back(it);   /* T99z98 */
    const int n = (int)kItems.size();
    static int sel = 0; if (sel >= n) sel = 0;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = PAGE_NONE; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    /* T99z83: "View games as" and "Download game art" are in the Games list's UI options now (Z) */
    if (e & 0x0100) { if (sel == n - 1) { g_page = PAGE_NONE; return; }
        if (kItems[sel].action && !strcmp(kItems[sel].action, "@gba")) { g_page = PAGE_GBASET; return; }   /* T99z70 */
        if (kItems[sel].action && !strcmp(kItems[sel].action, "@roms")) { g_roms_back = PAGE_SETTINGS; g_page = PAGE_ROMS; return; }   /* T99z88 */
        if (kItems[sel].action && !strcmp(kItems[sel].action, "@pads")) { g_page = PAGE_PADS; return; }   /* T99z97 */
        if (kItems[sel].action && kItems[sel].action[0] == '@') { g_page = PAGE_CARD; g_card_back = PAGE_SETTINGS; return; } if (kItems[sel].action) run_tool(kItems[sel].action); }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Launcher Settings");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 230 * s, y0 = 90 * s, rh = (n > 9 ? 31.f : 34.f) * s;   /* T99z70: 10 rows fit above the help line */
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + 470 * s, y + rh - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s);
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), kItems[i].label);
    }
    text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 10 * s), IM_COL32(180, 175, 220, 255), kItems[sel].help, 0.5f);
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}

/* ---------------------------------------------------------------- T99z70: Launcher Settings > Game Boy games */
void gba_settings_page() {
    struct Row { const char* label; const char* action; const char* help; };
    static const Row kAll[] = {
        {"ROM folders...", "@roms", "Choose the Game Boy Advance, Game Boy Color and Game Boy games folders, each on its own."},   /* T99z88 */
        {"Add Game Boy games folder...", "GbaImport", "Add the games in a folder (.gba, .gbc, .gb) and get their box art."},   /* T99z85: + .gb / .gbc */
        {"Game Boy Advance BIOS file...", "GbaBios", "Choose your Game Boy Advance BIOS file (16 KB) for the Game Boy Player."},
        {"Game Boy / Game Boy Color BIOS file...", "GbBios", "Your Game Boy Color BIOS (2304 bytes) or Game Boy BIOS (256 bytes). Not chosen: BIOS\\GBC, BIOS\\GB."},   /* T99z85 */
        {"Original Game Boy games' colours", "@green", "Like the Game Boy Player: Game Boy Color BIOS colours. Original green: the first Game Boy's greens."},   /* T99z85 */
        {"Add Game Boy art from a folder...", "GbaArtFolder", "Pictures you downloaded (3D boxes, cartridges), matched by name."},
        {"Convert Game Boy games...", "GbaConvert", "Turn the Game Boy games into PC code, ready to play in the Game Boy Player (a few minutes each)."},   /* T99z71; T99z82 */
        {"Auto-load the Game Boy Player disc", "@auto", "On: choosing a Game Boy game also puts the Game Boy Player disc into the drive. Off: only the cartridge."},   /* T99z83 */
        {"Back", nullptr, ""}};
    /* T99z88: "ROM folders..." takes the place of the one "Add Game Boy games folder..." prompt (GC2PC_NO_ROMFOLDERS=1: the old row) */
    std::vector<Row> kRows; for (const Row& r : kAll) if (!r.action || (romfolders_on() ? strcmp(r.action, "GbaImport") : strcmp(r.action, "@roms"))) kRows.push_back(r);
    const int n = (int)kRows.size();
    static int sel = 0;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = PAGE_SETTINGS; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    const bool auto_row = kRows[sel].action && !strcmp(kRows[sel].action, "@auto");   /* T99z83 */
    const bool green_row = kRows[sel].action && !strcmp(kRows[sel].action, "@green");   /* T99z85 */
    if (auto_row && (e & (0x0001 | 0x0002 | 0x0100))) { g_gbp_autoload = !g_gbp_autoload; save_cfg(); }
    else if (green_row && (e & (0x0001 | 0x0002 | 0x0100))) { g_gb_green = !g_gb_green; save_cfg(); }
    else if (e & 0x0100) { if (!kRows[sel].action) { g_page = PAGE_SETTINGS; return; }
        if (!strcmp(kRows[sel].action, "@roms")) { g_roms_back = PAGE_GBASET; g_page = PAGE_ROMS; return; }   /* T99z88 */
        run_tool(kRows[sel].action); }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Game Boy Games");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 230 * s, y0 = 84 * s, rh = (n > 7 ? 30.f : 34.f) * s;   /* T99z85: 8 rows and 4 lines fit above the buttons */
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + 470 * s, y + rh - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s);
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), kRows[i].label);
        if (kRows[i].action && !strcmp(kRows[i].action, "@auto")) text_at(dl, 19 * s, ImVec2(x0 + 460 * s, y), IM_COL32(150, 230, 180, 255), g_gbp_autoload ? "<  On  >" : "<  Off  >", 1.f);
        if (kRows[i].action && !strcmp(kRows[i].action, "@green")) text_at(dl, 17 * s, ImVec2(x0 + 640 * s, y + 2 * s), IM_COL32(150, 230, 180, 255), g_gb_green ? "<  Original green  >" : "<  Like the Game Boy Player  >", 1.f);
    }
    int per[3] = {0, 0, 0}; for (const Cart& c : g_carts) per[c.sys]++;   /* T99z85 */
    char cnt[160]; snprintf(cnt, sizeof cnt, "Games in the Game Boy library: %d Game Boy Advance, %d Game Boy Color, %d Game Boy", per[0], per[1], per[2]);
    const std::string bios = g_gba_bios.empty() ? std::string("Game Boy Advance BIOS: not chosen yet") : "Game Boy Advance BIOS: " + g_gba_bios;
    const std::string cb = bios_for(1), gbios = g_gb_bios.empty() ? bios_in("GB", 256) : g_gb_bios;
    const std::string bios2 = "Game Boy Color BIOS: " + (cb.empty() ? std::string("not found") : cb) + "     Game Boy BIOS: " + (gbios.empty() ? std::string("not found") : gbios);
    dl->PushClipRect(ImVec2(20 * s, 0), ImVec2(ds.x - 20 * s, ds.y), true);
    text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 6 * s), IM_COL32(180, 175, 220, 255), kRows[sel].help, 0.5f);
    text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 34 * s), IM_COL32(170, 230, 190, 255), cnt, 0.5f);
    text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 55 * s), IM_COL32(170, 230, 190, 255), bios.c_str(), 0.5f);
    text_at(dl, 13 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 76 * s), IM_COL32(170, 230, 190, 255), bios2.c_str(), 0.5f);
    dl->PopClipRect();
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}

/* ---------------------------------------------------------------- T99z88 gc2pc_romfolders: Launcher Settings > ROM folders */
void roms_page() {
    struct Row { const char* label; const char* action; const char* sub; const char* help; };
    static const Row kRows[] = {
        {"GameCube games folder...", "RomFolderGC", "GC", "The folder 'Convert games...' lists: .iso / .gcm images and extracted discs (subfolders too)."},
        {"Game Boy Advance games folder...", "RomFolderGBA", "GBA", "Its .gba games are added to the Game Boy Advance list, with box art."},
        {"Game Boy Color games folder...", "RomFolderGBC", "GBC", "Its .gbc games are added to the Game Boy Color list, with box art."},
        {"Game Boy games folder...", "RomFolderGB", "GB", "Its .gb games are added to the Game Boy list, with box art."},
        {"Back", nullptr, nullptr, ""}};
    const int n = (int)(sizeof kRows / sizeof *kRows);
    static int sel = 0;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = g_roms_back; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    if (e & 0x0100) { if (!kRows[sel].action) { g_page = g_roms_back; return; } run_tool(kRows[sel].action); }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "ROM Folders");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 230 * s, y0 = 90 * s, rh = 58.f * s;
    dl->PushClipRect(ImVec2(20 * s, 0), ImVec2(ds.x - 20 * s, ds.y), true);
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + 470 * s, y + (kRows[i].sub ? rh - 8 * s : 30 * s)), IM_COL32(120, 100, 220, 120), 5.f * s);
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), kRows[i].label);
        if (kRows[i].sub) {   /* the folder in use: the chosen one, else Roms\<system> next to gc2pc */
            const std::string& c = g_rom_dir[i];
            const std::string shown = !c.empty() ? c : ((gc2pc_root().parent_path() / "Roms" / kRows[i].sub).string() + "   (not chosen: the default)");
            text_at(dl, 14 * s, ImVec2(x0 + 14 * s, y + 25 * s), IM_COL32(150, 230, 180, 255), shown.c_str());
        }
    }
    text_at(dl, 15 * s, ImVec2(ds.x * 0.5f, y0 + (n - 1) * rh + 44 * s), IM_COL32(180, 175, 220, 255), kRows[sel].help, 0.5f);
    dl->PopClipRect();
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}

/* ---------------------------------------------------------------- T99z99: Memory Cards (create a card; the cards in slots A and B) */
/* "Create a memory card" makes MemoryCards\Memory Card <n>.raw (a formatted 2043-block card, Dolphin's format) and asks where it
 * goes: slot A, slot B or neither.  Slot A / slot B: Left / Right choose among the cards in MemoryCards (slot A also "the games'
 * own saves", slot B "empty"); a card goes in one slot at a time.  The old rows insert any card image or folder of saves into
 * slot B.  Everything is kept in memorycards.ini and used by every converted game. */
std::vector<std::string> made_cards() {   /* MemoryCards\*.raw as "MemoryCards/<name>.raw", by name */
    std::vector<std::string> v; std::error_code ec;
    for (auto it = std::filesystem::directory_iterator("MemoryCards", ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const std::string n = it->path().filename().string(); std::string ext = it->path().extension().string();
        for (auto& ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".raw" && it->is_regular_file(ec)) v.push_back("MemoryCards/" + n);
    }
    std::sort(v.begin(), v.end()); return v;
}
std::string card_label(const std::string& p) {   /* "Memory Card 1" for MemoryCards/Memory Card 1.raw; a folder's or file's own name otherwise */
    std::string n = std::filesystem::path(p).filename().string(); if (n.empty()) n = p;
    if (n.size() > 4 && (n.substr(n.size() - 4) == ".raw" || n.substr(n.size() - 4) == ".RAW")) n.resize(n.size() - 4);
    return n;
}
std::string g_new_card;   /* the card just made, for the "insert it into" page */
void card_to_slot(int slot, const std::string& v) {   /* slot 0 = A, 1 = B; "" takes the card out */
    if (slot == 0) { if (!v.empty() && v == g_card_b_path) { g_card_b_path.clear(); hle_card_insert_b(""); }   /* one slot at a time */
                     g_card_a_path = v; hle_card_insert_a(v.c_str()); }
    else { if (!v.empty() && v == g_card_a_path) { g_card_a_path.clear(); hle_card_insert_a(""); }
           g_card_b_path = v; hle_card_insert_b(v.c_str()); }
    save_cards(); save_cfg();
}
std::string g_card_msg; bool g_card_msg_err = false;
void card_page() {
    static int sel = 0; const int n = 6;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = g_card_back; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    const std::vector<std::string> cards = made_cards();
    if ((sel == 1 || sel == 2) && (e & 0x0103)) {   /* Left / Right / A: the next card for that slot */
        std::vector<std::string> opts = {""}; for (const auto& c : cards) opts.push_back(c);
        const std::string& cur = sel == 1 ? g_card_a_path : g_card_b_path;
        int i = 0; for (int k = 0; k < (int)opts.size(); k++) if (opts[k] == cur) i = k;
        if (i == 0 && !cur.empty()) { opts.push_back(cur); i = (int)opts.size() - 1; }   /* a card from elsewhere stays one of the choices */
        i = (i + ((e & 0x0001) ? (int)opts.size() - 1 : 1)) % (int)opts.size();
        card_to_slot(sel == 1 ? 0 : 1, opts[(size_t)i]); g_card_msg.clear();
    } else if (e & 0x0100) {
        if (sel == 0) {
            std::error_code ec; std::filesystem::create_directories("MemoryCards", ec);
            std::string p; for (int k = 1; k < 1000; k++) { p = "MemoryCards/Memory Card " + std::to_string(k) + ".raw"; if (!std::filesystem::exists(p, ec)) break; }
            if (hle_card_make_image(p.c_str()) == 0) { g_new_card = p; g_page = PAGE_CARDINS; return; }
            g_card_msg = "The memory card could not be made (is the gc2pc folder writable?)."; g_card_msg_err = true;
        }
        else if (sel == 3) run_tool("CardImage");
        else if (sel == 4) run_tool("CardFolder");
        else { g_page = g_card_back; return; }
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Memory Cards");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 260 * s, y0 = 110 * s, rh = 36 * s;
    const std::string rows[6] = {"Create a memory card",
        "Slot A:  <  " + (g_card_a_path.empty() ? std::string("The games' own saves") : card_label(g_card_a_path)) + "  >",
        "Slot B:  <  " + (g_card_b_path.empty() ? std::string("Empty") : card_label(g_card_b_path)) + "  >",
        "Insert a card image into slot B...", "Insert a folder of saves into slot B...", "Back"};
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + 530 * s, y + rh - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s);
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), rows[i].c_str());
    }
    dl->PushClipRect(ImVec2(20 * s, 0), ImVec2(ds.x - 20 * s, ds.y), true);
    const char* help = sel == 0 ? "A new, empty 2043-block card (MemoryCards folder)."
                     : sel == 1 ? "Left / Right: the card in slot A, for every game."
                     : sel == 2 ? "Left / Right: the card in slot B, for every game."
                     : sel == 3 ? "A Dolphin card (.raw / .gcp): games never change it."
                     : sel == 4 ? "A folder of .gci saves." : "";
    text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 12 * s), IM_COL32(180, 175, 220, 255), help, 0.5f);
    if (!g_card_msg.empty()) text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 34 * s), g_card_msg_err ? IM_COL32(255, 170, 150, 255) : IM_COL32(170, 230, 190, 255), g_card_msg.c_str(), 0.5f);
    else if (sel == 2 && !g_card_b_path.empty() && g_card_b_path.rfind("MemoryCards/", 0) != 0)
        text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 34 * s), IM_COL32(170, 230, 190, 255), ("In slot B: " + g_card_b_path).c_str(), 0.5f);
    dl->PopClipRect();
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}
/* the card just made: into slot A, slot B, or neither */
void cardins_page() {
    static int sel = 0; const int n = 3;
    const uint16_t e = g_btn_edge; g_btn_edge = 0;
    if (e & 0x0200) { g_page = PAGE_CARD; return; }
    if (e & 0x0008) sel = (sel + n - 1) % n;
    if (e & 0x0004) sel = (sel + 1) % n;
    if (e & 0x0100) {
        if (sel < 2) card_to_slot(sel, g_new_card);
        g_card_msg = card_label(g_new_card) + (sel == 0 ? " is in slot A." : sel == 1 ? " is in slot B." : " was made (MemoryCards folder); it is in no slot."); g_card_msg_err = false;
        sel = 0; g_page = PAGE_CARD; return;
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    page_background(dl, "Insert the New Memory Card");
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const float x0 = ds.x * 0.5f - 230 * s, y0 = 150 * s, rh = 36 * s;
    text_at(dl, 17 * s, ImVec2(ds.x * 0.5f, 105 * s), IM_COL32(170, 230, 190, 255), (card_label(g_new_card) + " was made. Insert it into:").c_str(), 0.5f);
    static const char* kRows[] = {"Slot A", "Slot B", "Neither (just keep the card)"};
    for (int i = 0; i < n; i++) {
        const float y = y0 + i * rh;
        if (i == sel) dl->AddRectFilled(ImVec2(x0 - 10 * s, y - 4 * s), ImVec2(x0 + 470 * s, y + rh - 8 * s), IM_COL32(120, 100, 220, 120), 5.f * s);
        text_at(dl, 19 * s, ImVec2(x0, y), IM_COL32(240, 240, 250, 255), kRows[i]);
    }
    const std::string now = sel == 0 ? "Slot A now: " + (g_card_a_path.empty() ? std::string("the games' own saves") : card_label(g_card_a_path))
                          : sel == 1 ? "Slot B now: " + (g_card_b_path.empty() ? std::string("empty") : card_label(g_card_b_path)) : std::string("");
    text_at(dl, 14 * s, ImVec2(ds.x * 0.5f, y0 + n * rh + 12 * s), IM_COL32(180, 175, 220, 255), now.c_str(), 0.5f);
    float x = ds.x * 0.5f - 160 * s; const float y = ds.y - 40 * s;
    x = button_hint(dl, x, y, "A", kGreen, "Choose"); button_hint(dl, x, y, "B", kRed, "Back");
}
/* T99z66 gc2pc_xeverywhere: every BIOS screen other than the main cube (Memory Card, Options, Calendar, Game Play) shows the
 * X button for Launcher Settings in the top right, and X opens it there; the Memory Card screen also shows Y for slot B.
 * A (Games) stays on the main cube only.  GC2PC_NO_XEVERYWHERE=1: X only on the main cube, as before. */
bool x_everywhere() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_XEVERYWHERE") == NULL; return v != 0; }
void bios_screen_overlay() {
    const bool card = menu_state() == 4, x = x_everywhere();
    if (!card && !x) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    float bx = ds.x - (card ? (x ? 500.f : 330.f) : 190.f) * s; const float y = 12 * s;
    if (card) bx = button_hint(dl, bx, y, "Y", kGrey, "Memory cards");   /* T99z99 */
    if (x) button_hint(dl, bx, y, "X", kGrey, "Launcher Settings");
}
/* ---------------------------------------------------------------- the main cube: "Games" in the middle and the buttons */
void main_menu_overlay() {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 ds = ImGui::GetIO().DisplaySize; const float s = ui_scale();
    const bool centre = menu_state() == 0;   /* the cursor rests in the middle of the cube: A opens the Games menu */
    /* top right, clear of the BIOS's own button help at the bottom */
    const float y = 12 * s; float x = ds.x - 330 * s;
    x = button_hint(dl, x, y, "A", centre ? kGreen : IM_COL32(40, 170, 110, 110), centre ? "Games" : "Games (middle)");
    button_hint(dl, x, y, "X", kGrey, "Launcher Settings");
    if (g_inserted >= 0 && g_inserted < (int)g_games.size()) text_at(dl, 14 * s, ImVec2(14 * s, 14 * s), IM_COL32(160, 230, 180, 255), ("Disc: " + g_games[(size_t)g_inserted].title).c_str());
    if (gbacarts_on() && g_inserted >= 0 && g_inserted < (int)g_games.size() && is_player(g_games[(size_t)g_inserted]) && cart_in() >= 0)   /* T99z70 */
        text_at(dl, 14 * s, ImVec2(14 * s, 34 * s), IM_COL32(150, 220, 240, 255), ("Cartridge: " + g_carts[(size_t)cart_in()].title).c_str());
}
} // namespace

/* every use of a 200x32 I4 texture (gx_wrap.cpp tex_host): the cube's face labels mark the main menu as shown */
extern "C" void gc2pc_launcher_tex_use(const uint8_t* p) { if (p) g_label_used = g_frame; }

/* controller 1-4 as the BIOS reads them (platform_aurora.cpp platform_pad_read).  On the main cube A (cursor in the middle)
 * and X open the launcher's pages; while a page is open every button is the page's and the BIOS sees none. */
extern "C" void gc2pc_launcher_pad(int port, uint8_t out[12]) {
    if (!on()) return;
    uint16_t b = (uint16_t)(out[0] << 8 | out[1]);
    if (out[6] > 0xb0) b |= 0x0040; if (out[7] > 0xb0) b |= 0x0020;   /* T99z83: an analog trigger pressed most of the way is L / R */
    if (port == 0) {
        static int sy = 0, sx = 0; const int y = (int8_t)out[3], x = (int8_t)out[2];
        const int dy = y > 48 ? 1 : y < -48 ? -1 : 0, dx = x > 48 ? 1 : x < -48 ? -1 : 0;
        uint16_t st = 0; if (dy && dy != sy) st |= dy > 0 ? 0x0008 : 0x0004; if (dx && dx != sx) st |= dx > 0 ? 0x0002 : 0x0001; sy = dy; sx = dx;
        /* T99z62: a direction held on a page repeats (after 0.38 s, every 0.09 s), with the D-pad or the stick */
        uint16_t rep = 0;
        { static uint64_t since[4] = {0, 0, 0, 0}; static const uint16_t kDir[4] = {0x0008, 0x0004, 0x0001, 0x0002};
          const uint16_t held = (uint16_t)((b & 0x000f) | (dy > 0 ? 0x0008 : dy < 0 ? 0x0004 : 0) | (dx > 0 ? 0x0002 : dx < 0 ? 0x0001 : 0));
          const uint64_t t = SDL_GetTicksNS();
          for (int k = 0; k < 4; k++) {
              if (!(held & kDir[k]) || !g_page) { since[k] = 0; continue; }
              if (!since[k]) { since[k] = t; continue; }
              if (t - since[k] >= 380000000ull) { rep |= kDir[k]; since[k] = t - 380000000ull + 90000000ull; }
          } }
        const uint16_t edge = (uint16_t)((b & ~g_btn_prev) | (g_page ? (uint16_t)(st | rep) : 0)); g_btn_prev = b;
        if ((edge & 0x0500) && getenv("GC2PC_LAUNCHER_WATCH")) fprintf(stderr, "[lwatch] frame %u button %04x state %d label %u page %d\n", g_frame, edge, menu_state(), g_label_used, g_page);
        { static bool asked = false;   /* T99z97: the gc2pc launcher's "Calibrate sticks..." starts the menu on its Controllers page */
          if (!asked && g_bios_ready && g_page == PAGE_NONE) { asked = true; const char* op = getenv("GC2PC_OPEN_PAGE"); if (op && !strcmp(op, "controllers") && pads_page_on()) { g_page = PAGE_PADS; g_btn_edge = 0; } } }
        if (g_page == PAGE_NONE && g_bios_ready && main_menu()) {
            if ((edge & 0x0100) && menu_state() == 0) { g_page = PAGE_GAMES; g_btn_edge = 0; }
            else if (edge & 0x0400) { g_page = PAGE_SETTINGS; g_btn_edge = 0; }
        } else if (g_page == PAGE_NONE && g_bios_ready && x_everywhere() && (edge & 0x0400)) { g_page = PAGE_SETTINGS; g_btn_edge = 0;   /* T99z66 */
        } else if (g_page == PAGE_NONE && menu_state() == 4 && (edge & 0x0800)) { g_page = PAGE_CARD; g_card_back = PAGE_NONE; g_btn_edge = 0;
        } else if (g_page) g_btn_edge |= edge;
    }
    /* T99z62: buttons still held when a page closes stay away from the BIOS until they are let go (the A that chose "Back" in
     * Launcher Settings opened the Memory Card screen the cursor was on); the stick likewise until it is centred */
    if (port == 0) {
        static int was_page = 0; static uint16_t mask = 0; static bool stick_mask = false;
        const int sx = (int8_t)out[2], sy = (int8_t)out[3]; const bool tilted = sx > 24 || sx < -24 || sy > 24 || sy < -24;
        if (was_page && !g_page) { mask = b; stick_mask = tilted; }
        was_page = g_page;
        if (!g_page) {
            mask &= b; if (!tilted) stick_mask = false;
            if (mask) { const uint16_t nb = (uint16_t)(b & ~mask); out[0] = (uint8_t)(nb >> 8); out[1] = (uint8_t)nb; if (mask & 0x0100) out[8] = 0; if (mask & 0x0200) out[9] = 0; }
            if (stick_mask) { out[2] = 0; out[3] = 0; }
        }
    }
    if (g_page) { memset(out, 0, 10); }   /* the BIOS sees an idle controller (err byte kept) */
}

/* the boot ROM starts the disc in the drive (Game Play): gc2pc's disc loader (extra.c gc2pc_bsloader) calls this from its
 * close().  The converted game starts and the launcher closes at once, as a GameCube leaves its menu for the game. */
namespace { void sram_poll(); }
extern "C" void gc2pc_launcher_boot(void) {
    if (g_inserted < 0 || g_inserted >= (int)g_games.size()) return;
    start_game(g_games[(size_t)g_inserted]);   /* does not come back unless the game could not be started */
}
/* ---------------------------------------------------------------- settings memory (SRAM)
 * The BIOS keeps its settings (language, sound, screen position, clock offset) in the SRAM, which the SDK reads into its
 * buffer (Scb) at start-up.  gc2pc's OSInit does not read any SRAM, so the buffer held zeros, the checksums failed and the
 * BIOS said "System settings were lost" and forced the clock setup every time.  In launcher mode the buffer is filled from
 * sram.bin next to the launcher, or with valid defaults (English, stereo, no offset); it is written back to sram.bin
 * whenever the BIOS changes it. */
extern "C" uint32_t hle_func_named(const char* name);
namespace {
uint32_t g_scb = 0;
uint8_t g_sram_saved[64];
uint32_t find_scb() {   /* __OSLockSram starts "lis rX, Scb@ha ... addi rY, rX, Scb@l" */
    const uint32_t f = hle_func_named("__OSLockSram"); if (!f) return 0;
    int reg = -1; uint32_t hi = 0;
    for (int i = 0; i < 8; i++) {
        const uint32_t w = rd32(f + 4u * (uint32_t)i), op = w >> 26;
        if (op == 15 && ((w >> 16) & 31) == 0) { reg = (int)((w >> 21) & 31); hi = w & 0xffffu; }
        else if (op == 14 && reg >= 0 && (int)((w >> 16) & 31) == reg) return (hi << 16) + (uint32_t)(int32_t)(int16_t)(w & 0xffffu);
    }
    return 0;
}
void sram_sum(uint8_t* s) {   /* SDK: checksum and inverse over the 4 half-words at 0x0C..0x13 */
    uint16_t a = 0, b = 0;
    for (int i = 0; i < 4; i++) { const uint16_t w = (uint16_t)(s[0x0c + 2 * i] << 8 | s[0x0d + 2 * i]); a = (uint16_t)(a + w); b = (uint16_t)(b + (uint16_t)~w); }
    s[0] = (uint8_t)(a >> 8); s[1] = (uint8_t)a; s[2] = (uint8_t)(b >> 8); s[3] = (uint8_t)b;
}
bool sram_ok(const uint8_t* s) { uint8_t t[64]; memcpy(t, s, 64); sram_sum(t); return !memcmp(t, s, 4) && (s[0] | s[1] | s[2] | s[3]); }
void sram_poll() {   /* write sram.bin when the BIOS changed its settings */
    if (!g_scb) return;
    const uint8_t* s = ram(g_scb);
    if (!memcmp(s, g_sram_saved, 64) || !sram_ok(s)) return;
    memcpy(g_sram_saved, s, 64);
    if (FILE* f = fopen("sram.bin", "wb")) { fwrite(s, 1, 64, f); fclose(f); fprintf(stderr, "[launcher] T99z58: BIOS settings saved (sram.bin)\n"); }
}
void sram_poll_fwd() { sram_poll(); }
} // namespace

extern "C" void gc2pc_launcher_osinit(void) {
    if (!on()) return;
    g_scb = find_scb();
    if (!g_scb) { fprintf(stderr, "[launcher] T99z58: the SDK's SRAM buffer was not found (no __OSLockSram)\n"); return; }
    uint8_t* s = ram(g_scb); uint8_t file[64]; bool loaded = false;
    if (FILE* f = fopen("sram.bin", "rb")) { loaded = fread(file, 1, 64, f) == 64 && sram_ok(file); fclose(f); }
    if (loaded) memcpy(s, file, 64);
    else if (!sram_ok(s)) {
        memset(s, 0, 64);
        s[0x13] = 0x2c;   /* flags: stereo + the bits a set-up console has (as a console's own SRAM) */
        sram_sum(s);
    }
    memcpy(g_sram_saved, s, 64);
    fprintf(stderr, "[launcher] T99z58: BIOS settings (SRAM at %08x) %s\n", g_scb, loaded ? "loaded from sram.bin" : "set to defaults");
}

/* every presented frame (game thread, platform_aurora.cpp menu_frame) */
extern "C" void gc2pc_launcher_frame(void) {
    if (!on()) return;
    static unsigned frames = 0; static bool cfg = false;
    frames++; g_frame = frames;
    if (!cfg) { cfg = true; load_cfg(); }
    if (frames % 60 == 0) sram_poll();
    /* a boot ROM that does not load the disc through the calls gc2pc knows (NTSC 1.0, whose disc calls the converter names one
     * place off) never reaches gc2pc's disc loader: then Game Play itself starts the inserted game */
    if (!g_swap_dir.empty() && frames >= g_swap_frame) { hle_launcher_insert(g_swap_dir.c_str()); g_swap_dir.clear(); g_insert_frame = frames; }   /* T99z63 */
    /* T99z63: only for a boot ROM that has never loaded a disc through gc2pc's loader in this run */
    if (g_inserted >= 0 && g_inserted < (int)g_games.size() && g_swap_dir.empty() && !hle_bsloader_ever() && !hle_bsloader_seen() && frames - g_insert_frame > 240 && menu_state() == 2 && !g_page) {
        static bool once = false; if (!once) { once = true; fprintf(stderr, "[launcher] T99z58: the boot ROM did not load the disc: Game Play starts the game directly\n"); gc2pc_launcher_boot(); } }
    if (frames % 30 == 15 && file_mtime("launcher.cfg") != g_cfg_mtime) load_cfg();   /* a tool changed it (slot B card) */
    if (frames % 30 == 20 && cardslots_on() && file_mtime("memorycards.ini") != g_cards_mtime) load_cards(ini_value("launcher.cfg", "card_b"));   /* T99z99 */
    bootgate_frame();
    lastdisc_frame();   /* T99z82 */
    pakmenu_frame();    /* T99z85 */
    if (artstream_on()) {   /* T99z65 */
        if (!g_as) { g_as = new ArtStream; std::thread(artstream_thread).detach(); }
        if (g_leave_game < 0) {   /* not while a game is about to start: its number in the list must not change */
            std::vector<Found> f; std::vector<FoundCart> c; bool got = false;
            { std::lock_guard<std::mutex> l(g_as->mu); if (g_as->ready) { f = std::move(g_as->out); c = std::move(g_as->carts); g_as->ready = false; got = true; } }
            if (got) { install_games(f, false); install_carts(c, false); }
        }
        upload_some_pics();
    }
    if (!artstream_on() && frames % 120 == 60 && g_scanned) { static long long sig = 0; const long long now = games_signature(); if (sig && now != sig) g_art_dirty = true; sig = now; }
    if (ImGui::GetCurrentContext() && frames > 1) {
        /* T99z71 gc2pc_pageswap: a page that opens another page returns without drawing; the new page is drawn in the same frame
         * (its buttons were taken: it sees none), or the BIOS screen under the pages showed for that frame.  GC2PC_NO_PAGESWAP=1: off. */
        static int swap_off = -1; if (swap_off < 0) swap_off = getenv("GC2PC_NO_PAGESWAP") != NULL;
        for (int pass = 0; pass < 2; pass++) {
            const int before = g_page;
            if (g_page == PAGE_GAMES) games_page();
            else if (g_page == PAGE_SETTINGS) settings_page();
            else if (g_page == PAGE_CARD) card_page();
            else if (g_page == PAGE_CARDINS) cardins_page();   /* T99z99 */
            else if (g_page == PAGE_GBA) gba_page();               /* T99z70 */
            else if (g_page == PAGE_GBASET) gba_settings_page();   /* T99z70 */
            else if (g_page == PAGE_UIOPT) uiopt_page();            /* T99z83 */
            else if (g_page == PAGE_ROMS) roms_page();              /* T99z88 */
            else if (g_page == PAGE_PADS) pads_page();              /* T99z97 */
            else if (g_page == PAGE_PADCAL) padcal_page();          /* T99z97 */
            else if (g_page == PAGE_PADLIGHT) padlight_page();      /* T99z97 */
            if (swap_off || g_page == before || g_page == PAGE_NONE) break;
        }
        if (g_page == PAGE_NONE) {
            if (g_bios_ready && main_menu()) main_menu_overlay();
            else if (g_bios_ready) bios_screen_overlay();   /* T99z66: was the Memory Card screen only */
        }
        if (g_leave_game >= 0) {   /* T99z62: Start on the Games page: fade to black, then the game */
            const float t = (float)(SDL_GetTicksNS() - g_leave_t0) * 1e-9f;
            const ImVec2 ds = ImGui::GetIO().DisplaySize;
            ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(0, 0), ds, IM_COL32(0, 0, 0, (int)(255 * std::min(1.f, t / 0.35f))));
            if (t >= 0.45f) { const int gi = g_leave_game; if (gi >= 0 && gi < (int)g_games.size()) start_game(g_games[(size_t)gi]); g_leave_game = -1; }
        }
    }
    if (const char* wl = getenv("GC2PC_LAUNCHER_WATCH")) {   /* diagnostics: "81483aac": log those words when they change */
        static uint32_t last[16]; static bool init;
        int i = 0;
        for (const char* q = wl; *q && i < 16; i++) { uint32_t a = (uint32_t)strtoul(q, (char**)&q, 16); if (!a) break;
            const uint32_t v = rd32(a); if (!init || v != last[i]) fprintf(stderr, "[lwatch] frame %u %08x = %u\n", frames, a, v);
            last[i] = v; while (*q == ',') q++; }
        init = true;
    }
}
/* hle/card.c: the folder that holds the converted games (their saves are slot A of the card screen) */
extern "C" const char* gc2pc_launcher_games_dir(void) { static std::string d; if (d.empty()) d = games_dir().string(); return d.c_str(); }
