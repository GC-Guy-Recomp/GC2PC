#include <aurora/gfx.h>   /* T99y: aurora_get_stats */
#if __has_include("game_title.h")
#include "game_title.h"
#endif
#ifndef GAME_TITLE
#define GAME_TITLE "GameCube game"
#endif
#ifndef GAME_NAME
#define GAME_NAME "game"
#endif
/* Windowed frontend on top of Aurora: window/renderer lifetime, frame presentation + pacing,
 * aspect-ratio policy, controller input (SDL gamepads via Aurora's PAD layer) and the ttyd.ini settings. */
/* standard headers first: they must not be pulled in inside extern "C" (MSVC's STL headers contain templates) */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
extern "C" {
#include "hle.h"
}
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <dolphin/gx.h>
#include <dolphin/pad.h>
#include <dolphin/vi.h>
#include <aurora/imgui.h>
#include <vector>
#include <algorithm>
#include <functional>
#include <SDL3/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <string>
#include <map>

#include "platform_aurora.h"
#include "achievements.h"   /* T99z98 gc2pc_retroach */

extern "C" void gx_end_pending(void);
extern "C" float g_gx_xscale;
extern "C" float g_gx_pscale;
extern "C" int g_gx_scan;   /* widescreen_scan: find the game's own aspect constant and widen it (see gx_wrap.cpp aspect_scan_observe) */
extern "C" float g_ws_cull_live;   /* T64c: widescreen pop-in fix: the wide factor the game's camera gets (gx_wrap.cpp ws_cull_k), 0 = off */
extern "C" int g_ws_patch;
extern "C" int ttyd_spawn_restart(void);
extern "C" int gc2pc_spawn_menu(void);   /* T99z82 gc2pc_resetsys (win_restart.cpp) */
extern "C" int gc2pc_spawn_menu_open(const char* open);   /* T99z85 gc2pc_gbpakmenu (win_restart.cpp) */
extern "C" int hle_gbp_change_pak(void);                  /* T99z85 (hle/gbplayer.c) */
extern "C" void ttyd_wait_for_parent(void);
extern "C" int gc2pc_handoff_child_init(int* x, int* y, int* w, int* h, int* fs); extern "C" int gc2pc_handoff_child_frame(void);   /* T99z62 (win_restart.cpp) */
extern "C" void ttyd_poke_f32(uint32_t addr, float v);
extern "C" uint32_t ttyd_peek_u32(uint32_t addr);
extern "C" int gx_hd_configure(const char*);
extern "C" int gx_hd_toggle(void);
extern "C" int hle_dvd_data_toggle(void);   /* T76: F5, when an asynchronous disc read's data arrives (hle/extra.c) */
extern "C" int gx_hd_count(void);
extern "C" void gx_hd_set(int);

static TtydConfig g_cfg;
static bool g_ready = false;
static AuroraWindowSize g_wsize;
static bool g_fast = false;
static bool g_paused = false;
extern "C" volatile int g_gx_trace;
extern "C" int g_tex_snapshot, g_tex_recheck;
extern "C" void ttyd_trace_frame_end();
static bool g_menu_open = false;
static std::string g_sig_saved, g_sig_boot_restart;
static bool g_restart_prompt = false, g_quit_prompt = false, g_ws_changed = false;
/* T99z82 gc2pc_resetsys: F1 > Reset System (Yes / No), back to the GameCube Menu (the BIOS).  GC2PC_NO_RESETSYS=1: no such item. */
static bool g_reset_prompt = false, g_reset_failed = false;
static bool resetsys_on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_RESETSYS") == NULL; return v != 0; }
static std::string cfg_sig(bool restart_only);
static void assign_ports(bool force);
static void ds_triggers_update(bool off_all);   /* T99z96 */
static void pads_flush();   /* T99z97 */
extern "C" int hle_launcher_mode(void);   /* T99z98c: the GameCube Menu */
static std::string g_pad_front;           /* T99z98c gc2pc_padfront: the controller that goes first for "Auto" ports */
static volatile int g_motor_on[4];   /* T99z96: the game's rumble motor per port (for gc2pc_dstrigrumble) */
static Gc2pcDlss g_dlss_boot;   /* T99z49/T99z50: the DLSS settings as written into ReShade.ini at start */
static unsigned g_pad_reads = 0, g_vblanks = 0;
extern "C" volatile long g_heartbeat;
static int g_menu_sel = 0;
static int g_menu_page = 0;           /* 0 = settings, 1 = keyboard controls, 2 = DLSS Settings (T99z49), 3 = RetroAchievements (T99z98) */
static int g_kb_capture = -1;         /* keyboard row waiting for a key press, or -1 */
static bool g_menu_skip_input = false; /* the key that was just bound must not also act on the menu */
static void menu_close();
static FILE* g_log = nullptr;

/* ------------------------------------------------------------------ config */
static std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
/* ---- keyboard controls: one key per game input, editable in the F1 menu ("Keyboard controls") and the .ini (kb_*) */
enum { KB_A, KB_B, KB_X, KB_Y, KB_START, KB_Z, KB_L, KB_R, KB_DUP, KB_DDOWN, KB_DLEFT, KB_DRIGHT,
       KB_SUP, KB_SDOWN, KB_SLEFT, KB_SRIGHT, KB_CUP, KB_CDOWN, KB_CLEFT, KB_CRIGHT, KB_COUNT };
static const char* const k_kb_ini[KB_COUNT] = {"kb_a", "kb_b", "kb_x", "kb_y", "kb_start", "kb_z", "kb_l", "kb_r",
    "kb_dpad_up", "kb_dpad_down", "kb_dpad_left", "kb_dpad_right", "kb_stick_up", "kb_stick_down", "kb_stick_left", "kb_stick_right",
    "kb_cstick_up", "kb_cstick_down", "kb_cstick_left", "kb_cstick_right"};
static const char* const k_kb_label[KB_COUNT] = {"A button", "B button", "X button", "Y button", "Start", "Z", "L trigger", "R trigger",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Stick up", "Stick down", "Stick left", "Stick right",
    "C-stick up", "C-stick down", "C-stick left", "C-stick right"};
static const int k_kb_default[KB_COUNT] = {SDL_SCANCODE_SPACE, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_E, SDL_SCANCODE_Q, SDL_SCANCODE_RETURN,
    SDL_SCANCODE_Z, SDL_SCANCODE_1, SDL_SCANCODE_3, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
    SDL_SCANCODE_W, SDL_SCANCODE_S, SDL_SCANCODE_A, SDL_SCANCODE_D, SDL_SCANCODE_I, SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L};
static std::string kb_name(int sc) {
    if (sc <= SDL_SCANCODE_UNKNOWN || sc >= SDL_SCANCODE_COUNT) return "none";
    const char* n = SDL_GetScancodeName((SDL_Scancode)sc); return (n && *n) ? std::string(n) : std::string("key ") + std::to_string(sc);
}
static int kb_parse(const std::string& v) {
    std::string lv = v; for (auto& ch : lv) ch = (char)tolower((unsigned char)ch);
    if (lv.empty() || lv == "none") return SDL_SCANCODE_UNKNOWN;
    if (lv.rfind("key ", 0) == 0) return atoi(lv.c_str() + 4);
    SDL_Scancode sc = SDL_GetScancodeFromName(v.c_str()); return (int)sc;
}
void ttyd_config_defaults(TtydConfig* c) {
    for (int i = 0; i < KB_COUNT; i++) c->kb[i] = k_kb_default[i];
    c->input_mode = 0;
    for (int i = 0; i < 4; i++) c->pad_assign[i] = -2; c->card_b[0] = 0; snprintf(c->pad_light, sizeof c->pad_light, "default");   /* T99z97 */
    c->window_width = 1920; c->window_height = 1080; c->fullscreen = 0; c->vsync = 1; c->msaa = 1; c->aniso = 16;   /* T99z10: anti-aliasing off by default (screenshots / EFB read-backs need it off) */
    c->aspect = TTYD_ASPECT_AUTO; c->backend = BACKEND_AUTO; c->fps = 60; c->speed = 1.0f; c->fast_speed = 4.0f;
    c->pause_on_focus_lost = 1; c->background_input = 0; c->render_scale = 0.f; c->audio = 1; c->volume = 1.0f; snprintf(c->texture_pack, sizeof c->texture_pack, "%s", "../TexturePacks"); c->texture_pack_on = 1; c->rumble = 1; c->trigger_feel = 2; c->trigger_rumble = 1; c->show_fps = 0; c->ws_fix = 1; c->ws_scan = 0; c->ws_cull = 0; c->kb_latch_ms = 120; c->audio_device[0] = 0; c->audio_driver[0] = 0; c->btn[0] = 0; c->btn[1] = 1; c->btn[2] = 2; c->btn[3] = 3;
    snprintf(c->game_dir, sizeof c->game_dir, "game"); snprintf(c->image, sizeof c->image, "ttyd.img");
    gc2pc_dlss_defaults(&c->dlss);   /* T99z49: DLSS off by default */
}
/* T99z10 gc2pc_aaoff: anti-aliasing is off by default now.  Every game's .ini written before this has msaa=4 in it (the old default,
 * saved with the other settings the first time the menu changed anything), so such an .ini is read with anti-aliasing off once; the
 * menu then saves aa_default_rev=1, and a later choice of 4x MSAA in the menu is kept.  GC2PC_NO_AAOFF=1: the .ini's value as before. */
static int g_aa_rev_seen;
static int ttyd_config_load_file(TtydConfig* c, const char* path);
int ttyd_config_load(TtydConfig* c, const char* path) {
    g_aa_rev_seen = 0;
    const int r = ttyd_config_load_file(c, path);
    if (r && c->msaa > 1 && g_aa_rev_seen < 1 && strcmp(path, "gc2pc_set.tmp") && !getenv("GC2PC_NO_AAOFF")) {
        c->msaa = 1;
        fprintf(stderr, "[ttyd] T99z10: anti-aliasing is off by default now; %s was saved before that, so it is read as Off (turn it on again in the F1 menu to keep 4x)\n", path);
    }
    return r;
}
static int ttyd_config_load_file(TtydConfig* c, const char* path) {
    FILE* f = fopen(path, "r"); if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string l = trim(line); if (l.empty() || l[0] == '#' || l[0] == ';' || l[0] == '[') continue;
        size_t eq = l.find('='); if (eq == std::string::npos) continue;
        std::string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
        for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
        std::string lv = v; for (auto& ch : lv) ch = (char)tolower((unsigned char)ch);
        auto b = [&]() { return lv == "1" || lv == "true" || lv == "yes" || lv == "on"; };
        if (k == "width") c->window_width = atoi(v.c_str());
        else if (k == "height") c->window_height = atoi(v.c_str());
        else if (k == "fullscreen") c->fullscreen = b();
        else if (k == "vsync") c->vsync = b();
        else if (k == "texture_snapshot") g_tex_snapshot = 0; /* disabled: freed snapshot buffers crashed Aurora texture hashing */
        else if (k == "texture_recheck") g_tex_recheck = atoi(v.c_str());
        else if (k == "msaa") { int m = atoi(v.c_str()); c->msaa = m <= 1 ? 1 : 4; }   /* WebGPU supports only 1x and 4x */
        else if (k == "aa_default_rev") g_aa_rev_seen = atoi(v.c_str());
        else if (k == "anisotropy") c->aniso = atoi(v.c_str());
        else if (k == "aspect") c->aspect = lv == "4:3" ? TTYD_ASPECT_4_3 : lv == "stretch" ? TTYD_ASPECT_STRETCH : lv == "16:9" ? TTYD_ASPECT_16_9 : lv == "21:9" ? TTYD_ASPECT_21_9 : lv == "48:9" ? TTYD_ASPECT_48_9 : TTYD_ASPECT_AUTO;
        else if (k == "backend") c->backend = lv == "d3d12" ? BACKEND_D3D12 : lv == "d3d11" ? BACKEND_D3D11 : lv == "vulkan" ? BACKEND_VULKAN : lv == "opengl" ? BACKEND_OPENGL : BACKEND_AUTO;
        else if (k == "render_scale") c->render_scale = (float)atof(v.c_str());
        else if (k == "texture_pack") { if (!v.empty()) snprintf(c->texture_pack, sizeof c->texture_pack, "%s", v.c_str()); }
        else if (k == "texture_pack_enabled") c->texture_pack_on = b();
        else if (k == "button_a" || k == "button_b" || k == "button_x" || k == "button_y") {
            std::string vv = v; for (auto& ch : vv) ch = (char)tolower((unsigned char)ch);
            int id = (vv == "south" || vv == "cross" || vv == "a") ? 0 : (vv == "west" || vv == "square" || vv == "x") ? 1 : (vv == "east" || vv == "circle" || vv == "b") ? 2 : (vv == "north" || vv == "triangle" || vv == "y") ? 3 : -1;
            if (id >= 0) c->btn[k[7] - 'a' == 0 ? 0 : k[7] == 'b' ? 1 : k[7] == 'x' ? 2 : 3] = id;
        }
        else if (k == "rumble") c->rumble = b();
        else if (k == "trigger_feel") { const int t = atoi(v.c_str()); c->trigger_feel = t < 0 ? 0 : t > 3 ? 3 : t; }   /* T99z96 */
        else if (k == "trigger_rumble") c->trigger_rumble = b();
        else if (k == "controller_light") { if (!v.empty()) snprintf(c->pad_light, sizeof c->pad_light, "%s", v.c_str()); }   /* T99z97 */
        else if (k == "show_fps") c->show_fps = b();
        else if (k == "widescreen_fixes") c->ws_fix = b();
        else if (k == "widescreen_scan") c->ws_scan = b();
        /* T64c: widescreen pop-in fix (gx_wrap.cpp rt_hook_mtxpersp).  T65: OFF by default and stored under a new key: widening the game's
         * own camera 4x at 48:9 broke games (Pokemon XD stopped loading after its logo movies, Super Monkey Ball 2 panicked after START)
         * and fixed none of the reported pop-in.  The old key "widescreen_culling" (written as 1 by T64c builds) is ignored on purpose. */
        else if (k == "widescreen_popin_fix") c->ws_cull = b();
        else if (k == "audio_driver") snprintf(c->audio_driver, sizeof c->audio_driver, "%s", v.c_str());
        else if (k == "audio_device") snprintf(c->audio_device, sizeof c->audio_device, "%s", v.c_str());
        else if (k == "kb_latch_ms") c->kb_latch_ms = atoi(v.c_str());
        else if (k == "input") c->input_mode = (lv == "keyboard") ? 1 : 0;
        else if (k.size() == 11 && k.rfind("controller", 0) == 0 && k[10] >= '1' && k[10] <= '4') {   /* T62: controller1..controller4 */
            int p = k[10] - '1'; c->pad_assign[p] = lv == "none" || lv == "off" ? -1 : (atoi(v.c_str()) >= 1 ? atoi(v.c_str()) - 1 : -2); }
        else if (k == "card_b") snprintf(c->card_b, sizeof c->card_b, "%s", v.c_str());
        else if (k.rfind("kb_", 0) == 0) { for (int i = 0; i < KB_COUNT; i++) if (k == k_kb_ini[i]) c->kb[i] = kb_parse(v); }
        else if (k == "audio") c->audio = b();
        else if (k == "volume") c->volume = (float)atof(v.c_str()) / 100.f;
        else if (k == "fps") c->fps = atoi(v.c_str());
        else if (k == "speed") c->speed = (float)atof(v.c_str());
        else if (k == "fast_speed") c->fast_speed = (float)atof(v.c_str());
        else if (k == "pause_on_focus_lost") c->pause_on_focus_lost = b();
        else if (k == "background_input") c->background_input = b();
        else if (k == "game_dir") snprintf(c->game_dir, sizeof c->game_dir, "%s", v.c_str());
        else if (k == "image") snprintf(c->image, sizeof c->image, "%s", v.c_str());
        /* T99z49 gc2pc_dlss: DLSS 5 / neural rendering (F1 > DLSS Settings; universal settings can set them for every game) */
        else if (k == "dlss") c->dlss.on = b();
        else if (k == "dlss_neural") c->dlss.neural = b();
        else if (k == "dlss_style") c->dlss.style = lv == "natural" ? 1 : lv == "cinematic" ? 2 : lv == "default" ? 0 : (atoi(v.c_str()) >= 0 && atoi(v.c_str()) <= 2 ? atoi(v.c_str()) : 0);
        else if (k == "dlss_preset") { int n = atoi(v.c_str()); c->dlss.preset = n < 0 || n > 3 ? 0 : n; }
        else if (k == "dlss_intensity") c->dlss.intensity = (float)atof(v.c_str());
        else if (k == "dlss_global_tone") c->dlss.global_tone = (float)atof(v.c_str());
        else if (k == "dlss_local_tone") c->dlss.local_tone = (float)atof(v.c_str());
        else if (k == "dlss_structure") c->dlss.structure = (float)atof(v.c_str());
        else if (k == "dlss_skin") c->dlss.skin = (float)atof(v.c_str());
        else if (k == "dlss_auto_mask") c->dlss.auto_mask = b();
        else if (k == "dlss_ui_correction") c->dlss.ui_correction = b();
        else if (k == "dlss_work_resolution") { int n = atoi(v.c_str()); c->dlss.work_res = n < 25 ? 25 : n > 100 ? 100 : n; }
        else if (k == "dlss_upscale") c->dlss.upscale = lv == "fsr1" || lv == "fsr" ? 1 : lv == "dlss" || lv == "dlss_sr" ? 2 : lv == "bilinear" ? 0 : (atoi(v.c_str()) >= 0 && atoi(v.c_str()) <= 2 ? atoi(v.c_str()) : 0);
        else if (k == "dlss_sharpness") c->dlss.sharpness = (float)atof(v.c_str());
        else if (k == "frame_gen") c->dlss.frame_gen = b();   /* T99z57: gc2pc's own frame generation (live) */
    }
    if (getenv("GC2PC_SHOT")) c->msaa = 1;   /* EFB readback (diagnostic screenshots) needs MSAA off */
    fclose(f); return 1;
}

/* -------------------------------------------------------------- aspect/scale */
/* Internal resolution. 0 = "native": render at the window's pixel size (best for any display, incl. 48:9).
 * N > 0 = N x the original 640x480 height (aspect widened to the window), e.g. 2 = 960p, 4 = 1920p tall.
 * Capped so no render target exceeds the 8192 px limit WebGPU guarantees. */
static const float k_scale_presets[] = {0.f, 1.f, 2.f, 3.f, 4.f, 6.f, 8.f};
static void apply_render_scale(float aspect) {
    float s = g_cfg.render_scale;
    if (s > 0.f) {
        float w_per_s = 480.f * (aspect > 4.f / 3.f ? aspect : 4.f / 3.f);   /* width of the target at scale 1 */
        float cap = 8192.f / w_per_s; if (cap < 1.f) cap = 1.f;
        if (s > cap) s = cap;
        if (s > 16.f) s = 16.f;
    }
    VISetFrameBufferScale(s);
    fprintf(g_log ? g_log : stderr, "[ttyd] render_scale=%.2f (effective %.2f)\n", g_cfg.render_scale, s);
}
/* Game-side widescreen (as in the Dolphin widescreen codes): the game's camera aspect constant (1.2666666 = 608/480, at 0x8041F6D8 in the
 * US build) is widened so the game itself frustum-culls for the wide view and builds wide projections.  Re-applied on every window/aspect
 * change (fullscreen switches happen after start-up); g_gx_pscale tells the GX layer how much the game's aspect was widened. */
/* the fixed shape of a "16:9 / 21:9 / 48:9" setting, 0 for the others */
static float fixed_aspect(TtydAspect a) { return a == TTYD_ASPECT_16_9 ? 16.f / 9.f : a == TTYD_ASPECT_21_9 ? 21.f / 9.f : a == TTYD_ASPECT_48_9 ? 48.f / 9.f : 0.f; }
/* order of the choices in the menu and on F10 */
static const TtydAspect k_aspect_order[] = {TTYD_ASPECT_AUTO, TTYD_ASPECT_4_3, TTYD_ASPECT_16_9, TTYD_ASPECT_21_9, TTYD_ASPECT_48_9, TTYD_ASPECT_STRETCH};
static const char* aspect_label(TtydAspect a) {
    switch (a) {
    case TTYD_ASPECT_AUTO: return "Auto (fit window)";
    case TTYD_ASPECT_4_3: return "4:3 (original)";
    case TTYD_ASPECT_16_9: return "16:9";
    case TTYD_ASPECT_21_9: return "21:9";
    case TTYD_ASPECT_48_9: return "48:9";
    default: return "Stretch 4:3 to window";
    }
}
static const char* aspect_ini(TtydAspect a) { return a == TTYD_ASPECT_4_3 ? "4:3" : a == TTYD_ASPECT_STRETCH ? "stretch" : a == TTYD_ASPECT_16_9 ? "16:9" : a == TTYD_ASPECT_21_9 ? "21:9" : a == TTYD_ASPECT_48_9 ? "48:9" : "auto"; }
static void aspect_step(int d) {
    const int n = (int)(sizeof k_aspect_order / sizeof *k_aspect_order); int i = 0;
    for (int j = 0; j < n; j++) if (k_aspect_order[j] == g_cfg.aspect) i = j;
    i = ((i + d) % n + n) % n; g_cfg.aspect = k_aspect_order[i];
}
extern "C" void gc2pc_set_fit_aspect(float a);   /* patched into Aurora's window.cpp (CMakeLists.txt): the shape the picture is fitted to */
static void ws_apply(float aspect) {
    static float last = -1.f;
    bool on = g_cfg.ws_fix && (g_cfg.aspect == TTYD_ASPECT_AUTO || fixed_aspect(g_cfg.aspect) > 0.f) && aspect > 4.f / 3.f + 0.001f;
    float ps = on ? aspect / (4.f / 3.f) : 1.0f;
    if (ps == last) return;
    if (last > 0.f) g_ws_changed = true;   /* the game builds its cameras at start-up: a different window shape needs a restart to look right */
    last = ps;
    /* Only poke the constant when it is really there (bits of 1.2666666f at start-up). Every other game has unrelated data or
     * code at this address (Melee: a variable; Kirby Air Ride: code; Pokemon XD: a pointer; DDR: text), so writing it blindly
     * corrupted them whenever the window was wider than 4:3. */
    static int has_const = -1;
    if (has_const < 0) has_const = ttyd_peek_u32(0x8041F6D8u) == 0x3FA22222u;
    /* T99z17 gc2pc_genericwide: the game's own aspect constant is no longer widened; the GX layer widens this game like every other one.
     * With the constant widened, Paper Mario TTYD placed its world-anchored 2D (battle menus, HP markers, speech bubbles) from the wide
     * camera into its 4:3 UI layout, which the same constant also widened: they landed toward the middle, away from the characters.
     * Widened by the GX layer, the scene and every camera that draws into the shown frame get the same factor, so anchored UI lines up
     * again (and the HUD stays in the middle 4:3).  Things just outside the old 4:3 view can be culled by the game (the pop-in fix
     * in F1 is the general remedy).  GC2PC_NO_GENERICWIDE=1: the constant is widened as before. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_GENERICWIDE") != NULL;
      static int said; if (has_const && !off && !said) { said = 1; fprintf(g_log ? g_log : stderr, "[ws] T99z17: the game's own aspect constant is left alone: the GX layer widens this game like the others\n"); }
      if (!off) has_const = 0; }
    if (has_const) ttyd_poke_f32(0x8041F6D8u, 1.2666666f * ps);
    /* g_gx_pscale is how much the GAME widened its own projection.  Only a game whose camera is rebuilt through a known constant (Paper Mario) does that;
     * for every other game it is 1, and the GX layer widens the horizontal field of view by the whole window ratio (vertical FOV kept, no stretching). */
    g_gx_pscale = has_const ? ps : 1.0f;
    g_ws_patch = on ? 1 : 0;
    fprintf(g_log ? g_log : stderr, "[ttyd] widescreen fixes %s: game aspect widened x%.3f (window aspect %.3f), GX widening %.3f\n", on ? "on" : "off", ps, aspect, g_gx_pscale);
}
static void apply_aspect() {
    g_gx_scan = g_cfg.ws_scan || (getenv("GC2PC_ASPECT_SCAN") && *getenv("GC2PC_ASPECT_SCAN") == '1');
    g_wsize = aurora_get_window_size();
    const float win_aspect = g_wsize.native_fb_height ? (float)g_wsize.native_fb_width / (float)g_wsize.native_fb_height : 4.f / 3.f;
    /* A fixed shape: lay the game out for that shape (as if the window had it) and fit the picture into the window,
     * centred, with bars on the sides or on top.  Game backgrounds that were only built for 4:3 may stop short of the edges. */
    const float fixed = fixed_aspect(g_cfg.aspect);
    const float aspect = fixed > 0.f ? fixed : win_aspect;
    gc2pc_set_fit_aspect(fixed > 0.f ? fixed : 4.f / 3.f);
    ws_apply(aspect);
    /* T64c pop-in fix: on with the widescreen game fixes, for a wide shape (Auto in a wide window, or 16:9 / 21:9 / 48:9).  The GX
     * layer takes this value once, when the game first sets up a camera; a later change shows "restart needed" (ws_apply). */
    g_ws_cull_live = (g_cfg.ws_fix && g_cfg.ws_cull && (g_cfg.aspect == TTYD_ASPECT_AUTO || fixed > 0.f) && aspect > 4.f / 3.f + 0.001f) ? aspect / (4.f / 3.f) : 0.0f;
    apply_render_scale(win_aspect);
    if (fixed > 0.f) {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
        g_gx_xscale = aspect > (4.f / 3.f) + 0.001f ? (4.f / 3.f) / aspect : 1.0f;
        fprintf(g_log ? g_log : stderr, "[ttyd] aspect %s: picture shaped %.3f:1 inside a %.3f:1 window (xscale %.3f)\n", aspect_label(g_cfg.aspect), fixed, win_aspect, g_gx_xscale);
        return;
    }
    switch (g_cfg.aspect) {
    case TTYD_ASPECT_4_3:     AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT); g_gx_xscale = 1.0f; break;      /* pillarbox */
    case TTYD_ASPECT_STRETCH: AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH); g_gx_xscale = 1.0f; break;  /* distort */
    default:                                                                                              /* true widescreen */
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
        g_gx_xscale = aspect > (4.f / 3.f) + 0.001f ? (4.f / 3.f) / aspect : 1.0f;
        if (aspect < (4.f / 3.f) - 0.001f) AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);   /* narrower than 4:3: letterbox */
        break;
    }
}

static void log_cb(AuroraLogLevel level, const char* module, const char* message, unsigned int len) {
    static const char* names[] = {"DEBUG", "INFO", "WARN", "ERROR", "FATAL"};
    FILE* o = g_log ? g_log : stderr;
    fprintf(o, "[%s %s] %.*s\n", names[level], module, (int)len, message); fflush(o);
    if (level == LOG_FATAL) {   /* also into the game log: the renderer log of a crash did not show it (Luigi's Mansion after its first cutscene, r47) */
        if (o != stderr) { fprintf(stderr, "[renderer FATAL %s] %.*s\n", module, (int)len, message); fflush(stderr); }
        fflush(o); abort();
    }
}

/* -------------------------------------------------------------------- init */
/* ------------------------------------------------------- live graph view
 * Several times a second, write what the game is doing - which host (HLE) functions it called since the last update,
 * the last GX call, frame count / fps, and where every guest thread is - to graphify-out/live_state.js, which
 * graphify-out/live_graph.html polls and lights up on the project graph.  On when that folder exists two levels up
 * (Ports/<Game>/ -> gc2pc/graphify-out) or GC2PC_LIVE names a folder; GC2PC_LIVE=0 turns it off. */
extern "C" { int hle_live_threads(char* out, int cap); extern const char* g_last_gx; extern volatile long g_heartbeat; }
/* T99z17: the live tables (g_live_*) are the current program's (recomp/progsw.h); every translation has them since T99z17. */
#include "progsw_rt.h"
static std::string g_live_path; static uint64_t g_live_t0;
static int SDLCALL live_thread(void*) {
    std::vector<unsigned> prev(g_live_n, 0);
    long last_hb = g_heartbeat; uint64_t last_t = SDL_GetTicksNS(), last_frame_t = last_t;
    std::string js; js.reserve(1 << 16); static char thr[16384];
    for (;;) {
        SDL_Delay(250);
        uint64_t now = SDL_GetTicksNS(); long hb = g_heartbeat;
        double dt = (double)(now - last_t) / 1e9; double fps = dt > 0 ? (double)(hb - last_hb) / dt : 0;
        if (hb != last_hb) last_frame_t = now;
        last_hb = hb; last_t = now;
        std::vector<std::pair<unsigned, unsigned>> d;
        if (prev.size() != g_live_n) prev.assign(g_live_n, 0);   /* T99z17: another program's table after a switch */
        for (unsigned i = 0; i < g_live_n; i++) { unsigned h = g_live_hits[i]; if (h != prev[i]) d.push_back({h - prev[i], i}); prev[i] = h; }
        std::sort(d.begin(), d.end(), [](auto& a, auto& b) { return a.first > b.first; });
        if (d.size() > 40) d.resize(40);
        hle_live_threads(thr, sizeof thr);
        unsigned lastid = g_live_last;
        char head[512];
        snprintf(head, sizeof head, "window.gc2pcLive&&window.gc2pcLive({\"game\":\"%s\",\"t\":%.2f,\"frame\":%ld,\"fps\":%.1f,\"stalled\":%.1f,\"last\":\"%s\",\"gx\":\"%s\",\"hits\":[",
                 GAME_NAME, (double)now / 1e9, hb, fps, (double)(now - last_frame_t) / 1e9,
                 lastid < g_live_n ? g_live_names[lastid] : "", g_last_gx ? g_last_gx : "");
        js = head;
        for (size_t k = 0; k < d.size(); k++) { char b[128]; snprintf(b, sizeof b, "%s[\"%s\",%u]", k ? "," : "", g_live_names[d[k].second], d[k].first); js += b; }
        js += "],\"threads\":"; js += thr; js += "});\n";
        /* timeline: one line a second next to the game's log (<game>_timeline.log), kept for after a stall or crash */
        static FILE* tl = nullptr; static int tick = 0;
        if (!tl) { tl = fopen(GAME_NAME "_timeline.log", "w"); if (tl) fprintf(tl, "# t(s) frame fps stalled(s) | last host call | last GX | top host calls (count) | guest threads\n"); }
        if (tl && ++tick % 4 == 0) {
            std::string top; for (size_t k = 0; k < d.size() && k < 6; k++) { char b[96]; snprintf(b, sizeof b, "%s%s(%u)", k ? " " : "", g_live_names[d[k].second], d[k].first); top += b; }
            std::string th = thr; for (auto& ch : th) if (ch == '"') ch = ' ';
            fprintf(tl, "%7.1f %7ld %5.1f %5.1f | %s | %s | %s | %s\n", (double)(now - g_live_t0) / 1e9, hb, fps, (double)(now - last_frame_t) / 1e9,
                    lastid < g_live_n ? g_live_names[lastid] : "-", g_last_gx ? g_last_gx : "-", top.c_str(), th.c_str());
            fflush(tl);
        }
        if (g_live_path.empty()) continue;
        std::string tmp = g_live_path + ".tmp";
        if (FILE* f = fopen(tmp.c_str(), "wb")) {
            fwrite(js.data(), 1, js.size(), f); fclose(f);
#ifdef _WIN32
            remove(g_live_path.c_str());   /* rename does not replace on Windows */
#endif
            rename(tmp.c_str(), g_live_path.c_str());
        }
    }
    return 0;
}
static void live_start() {
    const char* e = getenv("GC2PC_LIVE");
    g_live_t0 = SDL_GetTicksNS();
    if (!(e && !strcmp(e, "0"))) {
        std::string dir = e && *e ? e : "../../graphify-out";
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(dir.c_str(), &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
            g_live_path = dir + "/live_state.js";
            fprintf(stderr, "[live] writing the live graph state to %s\n", g_live_path.c_str());
        }
    }
    SDL_DetachThread(SDL_CreateThread(live_thread, "gc2pc_live", nullptr));   /* the timeline log is always written */
}

extern "C" int platform_init(const TtydConfig* cfg, int argc, char** argv) {
    g_cfg = *cfg;
    ttyd_wait_for_parent();
    g_log = fopen(GAME_NAME "_renderer.log", "w");
    g_sig_boot_restart = cfg_sig(true); g_sig_saved = cfg_sig(false);
    AuroraConfig ac = {};
    ac.appName = GAME_TITLE;
    ac.desiredBackend = cfg->backend;
    if (getenv("GC2PC_ALLOW_CPU")) ac.allowCpuAdapter = true;   /* diagnostics: software renderers (local test rig) */
#ifdef _WIN32
    if (cfg->backend == BACKEND_AUTO) ac.desiredBackend = BACKEND_VULKAN;   /* Dawn's D3D12 path needs a matching DXC build; Vulkan is the tested default */
#endif
    g_dlss_boot = cfg->dlss;
    if (gc2pc_dlss_state() == 1) {   /* T99z49 gc2pc_dlss: ReShade is loaded (main_aurora.cpp); DLSS 5 runs on the Direct3D 11 renderer */
        ac.desiredBackend = BACKEND_D3D11;
        fprintf(stderr, "[dlss] T99z49: Direct3D 11 renderer for DLSS (the Graphics API setting is kept for when DLSS is off)\n");
    }
    ac.msaa = (uint32_t)cfg->msaa; ac.maxTextureAnisotropy = (uint16_t)cfg->aniso;
    ac.vsync = cfg->vsync != 0; ac.startFullscreen = cfg->fullscreen != 0;
    ac.allowJoystickBackgroundEvents = cfg->background_input != 0;
    ac.pauseOnFocusLost = cfg->pause_on_focus_lost != 0;
    ac.windowWidth = (uint32_t)cfg->window_width; ac.windowHeight = (uint32_t)cfg->window_height;
    ac.windowPosX = -1; ac.windowPosY = -1;
    { int hx = 0, hy = 0, hw = 0, hh = 0, hfs = 0;   /* T99z62 gc2pc_handoff (win_restart.cpp): started by the GameCube Menu: open where its window is */
      if (gc2pc_handoff_child_init(&hx, &hy, &hw, &hh, &hfs)) { ac.windowPosX = hx; ac.windowPosY = hy; if (hw > 0 && hh > 0) { ac.windowWidth = (uint32_t)hw; ac.windowHeight = (uint32_t)hh; } ac.startFullscreen = hfs != 0; } }
    ac.logCallback = log_cb; ac.logLevel = LOG_INFO;
    ac.mem1Size = 0; ac.mem2Size = 0;            /* guest memory is managed by the recompiled runtime */
    AuroraInfo info = aurora_initialize(argc, argv, &ac);
    (void)info;
    apply_aspect();
    if (cfg->texture_pack[0]) { if (gx_hd_configure(cfg->texture_pack)) gx_hd_set(cfg->texture_pack_on); }
    GXSetViewport(0, 0, 608, 480, 0, 1);         /* harmless; real values come from the game */
    g_ready = aurora_begin_frame();
    g_ready = true;
    live_start();
    return 1;
}

/* T99z67 gc2pc_warmshaders: the converter runs the new .exe once with --gc2pc-warm-shaders.  It opens the renderer exactly as a
 * game run does (same settings, so the same GPU, API, colour formats and anti-aliasing), lets it build every pipeline this game
 * has used in earlier runs (pipeline_cache.db in the game's cache folder) into the shader cache (dawn_cache.db), and quits: no
 * game code runs.  Before, a new conversion's first run built them while the game played (the start-up rebuild runs slowed
 * down on purpose so frames keep coming), and until a pipeline was ready the draws using it were left out: graphics popped in
 * on the first run after converting.  Pipelines no earlier run has used are still built when the game first draws them. */
extern "C" int platform_warm_shaders(const TtydConfig* cfg, int argc, char** argv) {
    g_cfg = *cfg;
    g_log = fopen(GAME_NAME "_warm_renderer.log", "w");
    AuroraConfig ac = {};
    ac.appName = GAME_TITLE;
    ac.desiredBackend = cfg->backend;
    if (getenv("GC2PC_ALLOW_CPU")) ac.allowCpuAdapter = true;
#ifdef _WIN32
    if (cfg->backend == BACKEND_AUTO) ac.desiredBackend = BACKEND_VULKAN;   /* as platform_init */
#endif
    if (gc2pc_dlss_state() == 1) ac.desiredBackend = BACKEND_D3D11;   /* as platform_init: a DLSS game runs on Direct3D 11 */
    ac.msaa = (uint32_t)cfg->msaa; ac.maxTextureAnisotropy = (uint16_t)cfg->aniso;
    ac.vsync = cfg->vsync != 0; ac.startFullscreen = false;
    ac.windowWidth = 640; ac.windowHeight = 480; ac.windowPosX = -1; ac.windowPosY = -1;
    ac.logCallback = log_cb; ac.logLevel = LOG_INFO;
    ac.mem1Size = 0; ac.mem2Size = 0;
    const uint64_t t0 = SDL_GetTicks();
    AuroraInfo info = aurora_initialize(argc, argv, &ac);
    (void)info;
    if (SDL_Window* w = aurora_get_window()) SDL_HideWindow(w);
    uint32_t lastMade = ~0u, firstQueued = 0; uint64_t steady = SDL_GetTicks(); int timedOut = 0;
    for (;;) {
        SDL_PumpEvents();   /* (aurora_update waits for events while the window is hidden) */
        const AuroraStats* st = aurora_get_stats();
        const uint32_t q = st ? st->queuedPipelines : 0, made = st ? st->createdPipelines : 0;
        if (q > firstQueued) firstQueued = q;
        const uint64_t now = SDL_GetTicks();
        if (made != lastMade) { lastMade = made; steady = now; }
        if (q == 0 && now - steady >= 1500) break;
        if (now - t0 > 20ull * 60 * 1000) { timedOut = 1; break; }
        SDL_Delay(50);
    }
    fprintf(stderr, "[warm] T99z67: %u pipelines built ahead of the first run in %.1f s (%u were waiting at the start)%s\n", lastMade == ~0u ? 0 : lastMade,
            (double)(SDL_GetTicks() - t0) / 1000.0, firstQueued, timedOut ? "; stopped after 20 minutes, the game builds the rest while it plays" : "");
    fflush(stderr);
    aurora_shutdown();
    if (g_log) fclose(g_log);
    return 0;
}

extern "C" void rt_report(FILE* f, const char* why);   /* T99t: runtime/rt.c */
extern "C" volatile int g_render_wait_ok;   /* T99y: runtime/hle/thread.c gc2pc_render_wait_hook: game audio may run during aurora_begin_frame */
static void shutdown_and_exit(const char* why = "") {
    fprintf(stderr, "[exit] closing: %s\n", why); fflush(stderr);
    ds_triggers_update(true);   /* T99z96: the DualSense keeps a trigger effect until told otherwise */
    pads_flush();   /* T99z97: who was used to play */
    gc2pc_ra_shutdown();   /* T99z98 gc2pc_retroach: the RetroAchievements session ends */
    rt_report(stderr, "the game was closed: where it was at that moment");
    aurora_shutdown();
    if (g_log) fclose(g_log);
    exit(0);
}

static void handle_events() {
    if (hle_gbp_change_pak()) {   /* T99z85: the Player's Change Game Pak: the GameCube Menu opens on its Game Boy list */
        if (gc2pc_spawn_menu_open("gbalist")) shutdown_and_exit("Change Game Pak (Game Boy Player): the GameCube Menu's Game Boy list");
    }
    const AuroraEvent* ev = aurora_update();
    while (ev && ev->type != AURORA_NONE) {
        switch (ev->type) {
        case AURORA_EXIT: shutdown_and_exit("window closed / renderer exit event"); break;
        case AURORA_PAUSED: g_paused = true; break;
        case AURORA_UNPAUSED: g_paused = false; break;
        case AURORA_WINDOW_RESIZED: case AURORA_DISPLAY_SCALE_CHANGED: apply_aspect(); break;
        case AURORA_SDL_EVENT: {
            const SDL_Event& e = ev->sdl;
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && g_kb_capture >= 0) {   /* F1 menu: waiting for a key to bind */
                if (e.key.scancode != SDL_SCANCODE_ESCAPE) g_cfg.kb[g_kb_capture] = (int)e.key.scancode;
                g_kb_capture = -1; g_menu_skip_input = true;
            } else if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
                if (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))) {
                    SDL_Window* w = aurora_get_window();
                    SDL_SetWindowFullscreen(w, !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN));
                } else if (e.key.key == SDLK_F10) {      /* cycle aspect: auto -> 4:3 -> 16:9 -> 21:9 -> 48:9 -> stretch */
                    aspect_step(+1); apply_aspect();
                } else if (e.key.key == SDLK_F7 || e.key.key == SDLK_F8) {   /* internal resolution down / up */
                    const int n = (int)(sizeof k_scale_presets / sizeof *k_scale_presets); int i = 0;
                    for (int j = 0; j < n; j++) if (k_scale_presets[j] <= g_cfg.render_scale + 0.01f) i = j;
                    i += e.key.key == SDLK_F8 ? 1 : -1; if (i < 0) i = 0; if (i >= n) i = n - 1;
                    g_cfg.render_scale = k_scale_presets[i]; apply_aspect();
                } else if (e.key.key == SDLK_F12) {      /* debug: record the GX calls of the next frame */
                    g_gx_trace = 1; fprintf(stderr, "[ttyd] F12: recording one frame of GX calls to gxtrace_N.txt (N cycles 1-6)\n");
                } else if (e.key.key == SDLK_F1) {
                    if (g_menu_open) menu_close(); else { g_menu_open = true; g_menu_sel = 0; }
                } else if (e.key.key == SDLK_F5) {       /* T76: asynchronous disc read data: at the call (default) / with the completion (T74) */
                    int m = hle_dvd_data_toggle();
                    fprintf(g_log ? g_log : stderr, "[ttyd] DVD read data %s\n", m < 0 ? "mode fixed by GC2PC_DVD_EARLYDATA" : m ? "arrives with the completion (T74 mode)" : "arrives at the call (default)");
                } else if (e.key.key == SDLK_F9) {       /* HD texture pack on/off */
                    fprintf(g_log ? g_log : stderr, "[ttyd] HD textures %s\n", gx_hd_toggle() ? "on" : "off");
                } else if (e.key.key == SDLK_TAB && !(e.key.mod & SDL_KMOD_ALT)) {   /* hold Tab: fast-forward (not Alt+Tab) */
                    if (!g_fast) fprintf(g_log ? g_log : stderr, "[ttyd] fast-forward on\n");
                    g_fast = true;
                }
                else if (e.key.key == SDLK_F6) g_cfg.fps = (g_cfg.fps == 60) ? 30 : 60;
            } else if (e.type == SDL_EVENT_KEY_UP && e.key.key == SDLK_TAB) { if (g_fast) fprintf(g_log ? g_log : stderr, "[ttyd] fast-forward off\n"); g_fast = false; }
            break;
        }
        default: break;
        }
        ++ev;
    }
}


/* ------------------------------------------------------------- in-game menu */
/* Opened with L1 on a controller (the game does not use it) or F1.  D-pad/arrows select and change, A/Enter toggles,
 * B/Esc/L1/F1 closes.  Changes apply immediately and are written back to ttyd.ini when the menu closes. */
static void ini_set(std::string& text, const char* key, const std::string& val) {
    size_t pos = 0; std::string out; bool done = false;
    while (pos <= text.size()) {
        size_t e = text.find('\n', pos); std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        std::string t = trim(line); size_t eq = t.find('=');
        if (!done && !t.empty() && t[0] != ';' && t[0] != '#' && eq != std::string::npos) {
            std::string k = trim(t.substr(0, eq)); for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
            if (k == key) { out += std::string(key) + "=" + val; done = true; line.clear(); if (e != std::string::npos) out += "\n"; pos = e == std::string::npos ? text.size() + 1 : e + 1; continue; }
        }
        out += line; if (e != std::string::npos) out += "\n"; else break;
        pos = e + 1;
    }
    if (!done) { if (!out.empty() && out.back() != '\n') out += "\n"; out += std::string(key) + "=" + val + "\n"; }
    text = out;
}
/* T99z97: one key in another .ini (the GameCube Menu writes a game's controller_light) */
void gc2pc_ini_set_file(const std::string& path, const char* key, const std::string& val) {
    std::string text; if (FILE* f = fopen(path.c_str(), "rb")) { char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n); fclose(f); } else return;
    ini_set(text, key, val);
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
}
static void save_ini() {
    std::string text; if (FILE* f = fopen(GAME_NAME ".ini", "rb")) { char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n); fclose(f); }
    char b[64];
    ini_set(text, "aspect", aspect_ini(g_cfg.aspect));
    snprintf(b, sizeof b, "%g", g_cfg.render_scale); ini_set(text, "render_scale", b);
    snprintf(b, sizeof b, "%d", g_cfg.fps); ini_set(text, "fps", b);
    snprintf(b, sizeof b, "%g", g_cfg.speed); ini_set(text, "speed", b);
    snprintf(b, sizeof b, "%d", (int)(g_cfg.volume * 100.f + 0.5f)); ini_set(text, "volume", b);
    { static const char* nm[] = {"south", "west", "east", "north"};
      ini_set(text, "button_a", nm[g_cfg.btn[0]]); ini_set(text, "button_b", nm[g_cfg.btn[1]]);
      ini_set(text, "button_x", nm[g_cfg.btn[2]]); ini_set(text, "button_y", nm[g_cfg.btn[3]]); }
    ini_set(text, "backend", g_cfg.backend == BACKEND_D3D12 ? "d3d12" : g_cfg.backend == BACKEND_D3D11 ? "d3d11" : g_cfg.backend == BACKEND_VULKAN ? "vulkan" : "auto");
    ini_set(text, "msaa", std::to_string(g_cfg.msaa).c_str());
    ini_set(text, "aa_default_rev", "1");   /* T99z10 */
    ini_set(text, "rumble", g_cfg.rumble ? "1" : "0");
    ini_set(text, "trigger_feel", std::to_string(g_cfg.trigger_feel).c_str());   /* T99z96 */
    ini_set(text, "trigger_rumble", g_cfg.trigger_rumble ? "1" : "0");
    ini_set(text, "controller_light", g_cfg.pad_light);   /* T99z97 */
    ini_set(text, "show_fps", g_cfg.show_fps ? "1" : "0");
    ini_set(text, "widescreen_fixes", g_cfg.ws_fix ? "1" : "0");
    ini_set(text, "widescreen_scan", g_cfg.ws_scan ? "1" : "0");
    ini_set(text, "widescreen_popin_fix", g_cfg.ws_cull ? "1" : "0");
    ini_set(text, "audio_device", g_cfg.audio_device);
    ini_set(text, "audio_driver", g_cfg.audio_driver);
    { char b2[16]; snprintf(b2, sizeof b2, "%d", g_cfg.kb_latch_ms); ini_set(text, "kb_latch_ms", b2); }
    ini_set(text, "input", g_cfg.input_mode == 1 ? "keyboard" : "auto");
    for (int p = 0; p < 4; p++) { char k[16], v[16]; snprintf(k, sizeof k, "controller%d", p + 1);
        if (g_cfg.pad_assign[p] == -2) snprintf(v, sizeof v, "auto"); else if (g_cfg.pad_assign[p] < 0) snprintf(v, sizeof v, "none"); else snprintf(v, sizeof v, "%d", g_cfg.pad_assign[p] + 1);
        ini_set(text, k, v); }
    for (int i = 0; i < KB_COUNT; i++) ini_set(text, k_kb_ini[i], kb_name(g_cfg.kb[i]));
    ini_set(text, "texture_pack_enabled", g_cfg.texture_pack_on ? "1" : "0");
    {   /* T99z49 gc2pc_dlss */
        static const char* st[] = {"default", "natural", "cinematic"}; static const char* up[] = {"bilinear", "fsr1", "dlss"};
        const Gc2pcDlss& d = g_cfg.dlss; char f[32];
        ini_set(text, "dlss", d.on ? "1" : "0"); ini_set(text, "dlss_neural", d.neural ? "1" : "0");
        ini_set(text, "dlss_style", st[d.style < 0 || d.style > 2 ? 0 : d.style]); ini_set(text, "dlss_preset", std::to_string(d.preset).c_str());
        snprintf(f, sizeof f, "%.2f", d.intensity); ini_set(text, "dlss_intensity", f);
        snprintf(f, sizeof f, "%.2f", d.global_tone); ini_set(text, "dlss_global_tone", f);
        snprintf(f, sizeof f, "%.2f", d.local_tone); ini_set(text, "dlss_local_tone", f);
        snprintf(f, sizeof f, "%.2f", d.structure); ini_set(text, "dlss_structure", f);
        snprintf(f, sizeof f, "%.2f", d.skin); ini_set(text, "dlss_skin", f);
        ini_set(text, "dlss_auto_mask", d.auto_mask ? "1" : "0"); ini_set(text, "dlss_ui_correction", d.ui_correction ? "1" : "0");
        ini_set(text, "dlss_work_resolution", std::to_string(d.work_res).c_str()); ini_set(text, "dlss_upscale", up[d.upscale < 0 || d.upscale > 2 ? 0 : d.upscale]);
        snprintf(f, sizeof f, "%.2f", d.sharpness); ini_set(text, "dlss_sharpness", f);
        ini_set(text, "frame_gen", d.frame_gen ? "1" : "0");
    }
    SDL_Window* w = aurora_get_window();
    ini_set(text, "fullscreen", (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) ? "1" : "0");
    if (FILE* f = fopen(GAME_NAME ".ini", "wb")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
}
static std::string audio_dev_label(); static void audio_dev_step(int d);
enum { MI_UP = 1, MI_DOWN = 2, MI_LEFT = 4, MI_RIGHT = 8, MI_OK = 16, MI_BACK = 32, MI_L1 = 64 };
static unsigned poll_menu_pad() {
    unsigned m = 0; int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) {
        SDL_Gamepad* gp = SDL_GetGamepadFromID(ids[i]); if (!gp) gp = SDL_OpenGamepad(ids[i]); if (!gp) continue;
        auto bt = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(gp, b); };
        Sint16 ly = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY), lx = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
        if (bt(SDL_GAMEPAD_BUTTON_DPAD_UP) || ly < -16000) m |= MI_UP;
        if (bt(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || ly > 16000) m |= MI_DOWN;
        if (bt(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || lx < -16000) m |= MI_LEFT;
        if (bt(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || lx > 16000) m |= MI_RIGHT;
        if (bt(SDL_GAMEPAD_BUTTON_SOUTH)) m |= MI_OK;
        if (bt(SDL_GAMEPAD_BUTTON_EAST)) m |= MI_BACK;
        if (bt(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) m |= MI_L1;
    }
    if (ids) SDL_free(ids);
    return m;
}
struct MenuItem { std::string label; std::function<std::string()> value; std::function<void(int)> change; };
/* Settings are applied live, but only written to ttyd.ini by "Apply & Save".  Some settings only take effect after a restart. */
static std::string cfg_sig(bool restart_only) {
    char b[512];
    if (restart_only) snprintf(b, sizeof b, "%d|%d|%s|%d|%d", (int)g_cfg.backend, g_cfg.ws_fix, g_cfg.audio_driver, g_cfg.msaa, g_cfg.ws_cull);
    else snprintf(b, sizeof b, "%d|%d|%s|%s|%d|%g|%d|%g|%g|%d|%d|%d|%d%d%d%d|%d|%d|%d|%d|%d", (int)g_cfg.backend, g_cfg.ws_fix, g_cfg.audio_driver, g_cfg.audio_device,
        (int)g_cfg.aspect, g_cfg.render_scale, g_cfg.fps, g_cfg.speed, g_cfg.volume, g_cfg.rumble, g_cfg.show_fps, g_cfg.texture_pack_on,
        g_cfg.btn[0], g_cfg.btn[1], g_cfg.btn[2], g_cfg.btn[3], g_cfg.audio, g_cfg.kb_latch_ms, 0, 0, 0);
    std::string sig = b;
    if (!restart_only) { sig += "|kb" + std::to_string(g_cfg.input_mode); for (int i = 0; i < KB_COUNT; i++) sig += "," + std::to_string(g_cfg.kb[i]);
                         sig += "|pads"; for (int p = 0; p < 4; p++) sig += "," + std::to_string(g_cfg.pad_assign[p]); }
    {   /* T99z49 gc2pc_dlss: only DLSS on/off needs a restart once RenoDX is reachable (T99z50 gc2pc_dlsslive: live level 2 = all of
         * its settings live, 1 = neural on/off only); before that, or with another RenoDX build, its settings apply at the next start */
        const int lv = restart_only ? gc2pc_dlss_live_level() : 0;
        const Gc2pcDlss& d = lv >= 2 ? g_dlss_boot : g_cfg.dlss; char db[256];
        const int nr = lv >= 1 ? g_dlss_boot.neural : g_cfg.dlss.neural;
        snprintf(db, sizeof db, "|dlss%d,%d,%d,%d,%d,%g,%g,%g,%g,%g,%d,%d", g_cfg.dlss.on, restart_only ? 0 : g_cfg.dlss.frame_gen, nr, d.style, d.preset, d.intensity, d.global_tone, d.local_tone, d.structure, d.skin, d.auto_mask, d.ui_correction);
        sig += db;
        if (!restart_only) { snprintf(db, sizeof db, "|feed%d,%d,%g", g_cfg.dlss.work_res, g_cfg.dlss.upscale, g_cfg.dlss.sharpness); sig += db; }
    }
    return sig;
}
static void menu_close() { if (g_menu_open) { g_menu_open = false; g_restart_prompt = false; g_quit_prompt = false; g_reset_prompt = false; g_reset_failed = false; } g_menu_page = 0; g_kb_capture = -1; }
static bool restart_needed() { return cfg_sig(true) != g_sig_boot_restart || g_ws_changed; }
static void do_restart() {   /* save the settings, start a new copy of the game and quit this one */
    save_ini(); g_sig_saved = cfg_sig(false);
    if (ttyd_spawn_restart()) { SDL_Event ev; SDL_zero(ev); ev.type = SDL_EVENT_QUIT; SDL_PushEvent(&ev); menu_close(); }
    else fprintf(g_log ? g_log : stderr, "[ttyd] restart failed\n");
}
/* T99z57 gc2pc_framegen: gc2pc's own frame generation, in the renderer (runtime/patches/framegen.inc, patched into Aurora) */
extern "C" void gc2pc_fg_set(int on, float refresh_hz);
extern "C" void gc2pc_fg_get(unsigned* real_frames, unsigned* generated_frames, int* status, int* reason);
static float g_fg_shown_fps = 0.f;   /* frames shown per second with frame generation (real + generated), counted */
static float display_hz() {
    static float hz = 0.f; static unsigned n = 0;
    if ((n++ % 60) == 0) if (SDL_Window* w = aurora_get_window()) if (const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w))) hz = dm->refresh_rate;
    return hz;
}
static void fps_overlay() {
    static uint64_t last = 0, acc = 0; static unsigned n = 0; static double fps = 0, worst = 0, mx = 0;
    uint64_t t = SDL_GetTicksNS();
    if (last) { double ms = (double)(t - last) / 1e6; acc += t - last; n++; if (ms > mx) mx = ms; }
    last = t;
    static unsigned fr0 = 0, fg0 = 0;
    if (acc >= 500000000ull) {
        unsigned fr = 0, fg = 0; gc2pc_fg_get(&fr, &fg, nullptr, nullptr);
        g_fg_shown_fps = (float)((fr - fr0) + (fg - fg0)) * 1e9f / (float)acc; fr0 = fr; fg0 = fg;
        fps = n * 1e9 / (double)acc; worst = mx; acc = 0; n = 0; mx = 0;
    }
    if (!g_cfg.show_fps) return;
    ImGui::SetNextWindowPos(ImVec2(8.f, 8.f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##ttyd_fps", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs);
    ImGui::Text("%.1f FPS  (worst frame %.1f ms)", fps, worst);
    ImGui::End();
    /* T99z57: the frame-generation counter, bottom left: frames really shown per second (game frames + in-between frames) */
    int st = 0, why = 0; gc2pc_fg_get(nullptr, nullptr, &st, &why);
    if (g_cfg.dlss.frame_gen && (st == 1 || st == 2)) {
        const ImVec2 ds = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(8.f, ds.y - 8.f), ImGuiCond_Always, ImVec2(0.f, 1.f));
        ImGui::SetNextWindowBgAlpha(0.55f);
        ImGui::Begin("##gc2pc_fg_fps", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs);
        if (st == 1) ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.f, 1.f), "Frame generation: %.0f FPS", g_fg_shown_fps);
        else ImGui::TextColored(ImVec4(0.85f, 0.85f, 0.6f, 1.f), "Frame generation paused: %s", why == 1 ? "display refresh below 2x the game's FPS" : why == 2 ? "game below 20 FPS" : "starting");
        ImGui::End();
    }
}
/* An XFB the game filled with the CPU (see VISetNextFrameBuffer in runtime/hle/vi_dvd_pad.c): YUV 4:2:2 (Y0 U Y1 V)
 * converted to RGB and drawn over the whole window (4:3, pillarboxed), as long as the game keeps naming such frames. */
extern "C" uint8_t* g_mem;
extern "C" unsigned long long g_cs_fifo_ns, g_cs_arr_ns, g_cs_dsp_ns, g_cs_present_ns; extern "C" volatile int g_cs_where; extern "C" unsigned long long gc2pc_now_ns(void);   /* gc2pc_cpusplit (gx_wrap.cpp) */
extern "C" void gx_xfb_dims(unsigned* w, unsigned* h);
extern "C" bool aurora_imgui_update_texture(ImTextureID id, uint32_t width, uint32_t height, const void* rgba8);
static uint32_t g_cpuxfb_addr; static long g_cpuxfb_hb = -100;
extern "C" void platform_cpu_xfb(uint32_t addr) { g_cpuxfb_addr = addr; g_cpuxfb_hb = g_heartbeat; }
static bool cpuxfb_green() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_CPUXFBSCAN") != NULL; return v != 0; }
static void cpu_xfb_draw() {
    if (!g_cpuxfb_addr || g_heartbeat - g_cpuxfb_hb > 2) return;
    unsigned w, h; gx_xfb_dims(&w, &h); if (w > 720 || h > 576 || w < 2 || h < 2) return;
    static std::vector<uint8_t> rgba; rgba.resize((size_t)w * h * 4);
    const uint8_t* src = g_mem + (g_cpuxfb_addr & 0x01ffffffu);
    auto clamp8 = [](int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (unsigned y = 0; y < h; y++) for (unsigned x = 0; x + 1 < w; x += 2) {
        const uint8_t* q = src + ((size_t)y * w + x) * 2; int y0 = q[0] - 16, u = q[1] - 128, y1 = q[2] - 16, v = q[3] - 128;
        uint8_t* o = &rgba[((size_t)y * w + x) * 4];
        /* T99z81: XFB memory the game never wrote (all zero bytes; display copies stay on the GPU here) is black, not YUV 0,0,0
         * (bright green): SSX Tricky's movies leave the XFB's right 16 columns alone.  GC2PC_NO_CPUXFBSCAN=1: as before. */
        /* T99z89 gc2pc_xfbblack (SSX Tricky: a green line at the right edge of the boot videos).  Its movie player leaves the last pair of
         * each line as 00 00 00 7e: both brightness bytes 0 (below the darkest a video picture uses) with a stray colour byte, which
         * converted to a dark green column.  A pair whose two brightness values are both 0 is shown black too.  GC2PC_NO_XFBBLACK=1: off. */
        static int xb = -1; if (xb < 0) xb = getenv("GC2PC_NO_XFBBLACK") == NULL;
        if (((xb && !(q[0] | q[2])) || !(q[0] | q[1] | q[2] | q[3])) && !cpuxfb_green()) { for (int k = 0; k < 2; k++) { o[4 * k] = o[4 * k + 1] = o[4 * k + 2] = 0; o[4 * k + 3] = 255; } continue; }
        for (int k = 0; k < 2; k++) { int yy = (k ? y1 : y0) * 298; o[4 * k] = clamp8((yy + 409 * v + 128) >> 8); o[4 * k + 1] = clamp8((yy - 100 * u - 208 * v + 128) >> 8); o[4 * k + 2] = clamp8((yy + 516 * u + 128) >> 8); o[4 * k + 3] = 255; }
    }
    static ImTextureID tex = 0; static unsigned tw, th;
    if (!tex || tw != w || th != h) { tex = aurora_imgui_add_texture(w, h, rgba.data()); tw = w; th = h; }
    else aurora_imgui_update_texture(tex, w, h, rgba.data());
    ImGuiIO& io = ImGui::GetIO(); float W = io.DisplaySize.x, H = io.DisplaySize.y, dw = H * 4.f / 3.f, dh = H;
    if (dw > W) { dw = W; dh = W * 3.f / 4.f; }
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 255));
    dl->AddImage(tex, ImVec2((W - dw) * .5f, (H - dh) * .5f), ImVec2((W + dw) * .5f, (H + dh) * .5f));
}
extern "C" void gc2pc_launcher_frame(void);   /* T99z58 runtime/launcher.cpp: the GameCube menu launcher (only in its own build) */
extern "C" void gc2pc_launcher_pad(int port, uint8_t out[12]);
static void menu_frame() {
    gc2pc_launcher_frame();
    gc2pc_dlss_poll();   /* T99z49: hooks RenoDX's key reads once ReShade has loaded it */
    { static bool synced = false; if (!synced && gc2pc_dlss_live_level() >= 2) { synced = true; gc2pc_dlss_apply(&g_cfg.dlss); } }   /* T99z50: F1 changes made before RenoDX was reachable */
    gc2pc_fg_set(g_cfg.dlss.frame_gen, display_hz());   /* T99z57: live, read by the renderer at the next frame */
    cpu_xfb_draw();
    fps_overlay();
    gc2pc_ra_draw();   /* T99z98 gc2pc_retroach: achievement pop-ups */
    static unsigned prev = 0; static uint64_t held_since[8] = {0}; 
    unsigned now_bits = poll_menu_pad(); uint64_t t = SDL_GetTicksNS();
    unsigned pressed = now_bits & ~prev;
    /* auto-repeat for directions */
    static const unsigned dirs[4] = {MI_UP, MI_DOWN, MI_LEFT, MI_RIGHT};
    for (int i = 0; i < 4; i++) {
        if (!(now_bits & dirs[i])) { held_since[i] = 0; continue; }
        if (pressed & dirs[i]) held_since[i] = t;
        else if (t - held_since[i] > 450000000ull) { pressed |= dirs[i]; held_since[i] = t - 350000000ull; }
    }
    prev = now_bits;
    if (!g_menu_open) { if (pressed & MI_L1) { g_menu_open = true; g_menu_sel = 0; g_menu_page = 0; } return; }
    /* while a key is being bound, or right after (that key press must not also navigate), ignore menu input */
    const bool skip = g_menu_skip_input || g_kb_capture >= 0; g_menu_skip_input = false;
    if (g_kb_capture >= 0 && (pressed & MI_BACK)) { g_kb_capture = -1; pressed = 0; }
    if (skip) pressed = 0;
    if (pressed & MI_BACK && g_menu_page != 0) { g_menu_page = 0; g_menu_sel = 0; pressed = 0; }
    if (pressed & (MI_L1 | MI_BACK)) { menu_close(); return; }

    const float aspect = g_wsize.native_fb_height ? (float)g_wsize.native_fb_width / (float)g_wsize.native_fb_height : 16.f / 9.f;
    (void)aspect;
    std::vector<MenuItem> items;
    auto preset_idx = [&]() { const int n = (int)(sizeof k_scale_presets / sizeof *k_scale_presets); int i = 0; for (int j = 0; j < n; j++) if (k_scale_presets[j] <= g_cfg.render_scale + 0.01f) i = j; return i; };
    items.push_back({"Resolution", [&]() {
        float s = k_scale_presets[preset_idx()]; if (s == 0.f) return std::string("Native (window size)");
        char b[48]; snprintf(b, sizeof b, "%gx  (%g p tall)", s, 480.0 * s); return std::string(b); },
        [&](int d) { const int n = (int)(sizeof k_scale_presets / sizeof *k_scale_presets); int i = preset_idx() + d; i = i < 0 ? n - 1 : (i >= n ? 0 : i);
                     g_cfg.render_scale = k_scale_presets[i]; apply_aspect(); }});
    items.push_back({"Aspect ratio", [&]() { return std::string(aspect_label(g_cfg.aspect)); },
        [&](int d) { aspect_step(d); apply_aspect(); }});
    items.push_back({"Frame rate", [&]() { return std::string(g_cfg.fps <= 30 ? "30 fps (original cap)" : "60 fps"); },
        [&](int) { g_cfg.fps = g_cfg.fps <= 30 ? 60 : 30; }});
    items.push_back({"Game speed", [&]() { char b[24]; snprintf(b, sizeof b, "%g%%", g_cfg.speed * 100.0); return std::string(b); },
        [&](int d) { static const float sp[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 3.0f}; int n = (int)(sizeof sp / sizeof *sp), i = 2;
                     for (int j = 0; j < n; j++) if (sp[j] <= g_cfg.speed + 0.01f) i = j; i += d; if (i < 0) i = 0; if (i >= n) i = n - 1; g_cfg.speed = sp[i]; }});
    items.push_back({"Fullscreen", [&]() { return std::string((SDL_GetWindowFlags(aurora_get_window()) & SDL_WINDOW_FULLSCREEN) ? "On" : "Off"); },
        [&](int) { SDL_Window* w = aurora_get_window(); SDL_SetWindowFullscreen(w, !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN)); }});
    items.push_back({"HD textures", [&]() {
            int n = gx_hd_count();
            if (n <= 0) return std::string("No pack found (put it in the TexturePacks folder)");
            char b[64]; snprintf(b, sizeof b, "%s (%d textures)", g_cfg.texture_pack_on ? "On" : "Off", n); return std::string(b); },
        [&](int) { if (gx_hd_count() > 0) { g_cfg.texture_pack_on = !g_cfg.texture_pack_on; gx_hd_set(g_cfg.texture_pack_on); } }});
    items.push_back({"Volume", [&]() { char b[16]; snprintf(b, sizeof b, "%d%%", (int)(g_cfg.volume * 100.f + 0.5f)); return std::string(b); },
        [&](int d) { int v = (int)(g_cfg.volume * 100.f + 0.5f) + d * 10; if (v < 0) v = 0; if (v > 100) v = 100; g_cfg.volume = v / 100.f; }});
    items.push_back({"Audio output", [&]() { return audio_dev_label(); }, [&](int d) { audio_dev_step(d); }});
    items.push_back({"Audio driver (restart)", [&]() { return std::string(g_cfg.audio_driver[0] ? g_cfg.audio_driver : "Auto"); },
        [&](int d) { static const char* drv[] = {"", "wasapi", "directsound"}; int i = 0; for (int j = 0; j < 3; j++) if (!strcmp(drv[j], g_cfg.audio_driver)) i = j;
                     snprintf(g_cfg.audio_driver, sizeof g_cfg.audio_driver, "%s", drv[(i + (d < 0 ? 2 : 1)) % 3]); }});
    static const char* pos_name[] = {"Cross / bottom", "Square / left", "Circle / right", "Triangle / top"};
    items.push_back({"Face button layout", [&]() {
        bool sq = g_cfg.btn[0] == 0 && g_cfg.btn[1] == 1 && g_cfg.btn[2] == 2 && g_cfg.btn[3] == 3;
        bool ci = g_cfg.btn[0] == 0 && g_cfg.btn[1] == 2 && g_cfg.btn[2] == 1 && g_cfg.btn[3] == 3;
        return std::string(sq ? "Square = B (default)" : ci ? "Circle = B" : "Custom"); },
        [&](int) { bool sq = g_cfg.btn[1] == 1 && g_cfg.btn[2] == 2; int v[4] = {0, sq ? 2 : 1, sq ? 1 : 2, 3}; for (int i = 0; i < 4; i++) g_cfg.btn[i] = v[i]; }});
    for (int bi = 0; bi < 4; bi++) {
        static const char* gl[] = {"  Game A button", "  Game B button", "  Game X button", "  Game Y button"};
        items.push_back({gl[bi], [&, bi]() { return std::string(pos_name[g_cfg.btn[bi]]); },
            [&, bi](int d) { g_cfg.btn[bi] = (g_cfg.btn[bi] + d + 4) % 4; }});
    }
    items.push_back({"Graphics API (restart)", [&]() {
        if (gc2pc_dlss_state() == 1) return std::string("Direct3D 11 (while DLSS is on)");   /* T99z49 */
        return std::string(g_cfg.backend == BACKEND_D3D12 ? "Direct3D 12 (experimental)" : g_cfg.backend == BACKEND_D3D11 ? "Direct3D 11 (experimental)" : g_cfg.backend == BACKEND_VULKAN ? "Vulkan" : "Auto"); },
        [&](int d) { static const AuroraBackend order[] = {BACKEND_AUTO, BACKEND_D3D12, BACKEND_D3D11, BACKEND_VULKAN}; int i = 0;
                     for (int j = 0; j < 4; j++) if (order[j] == g_cfg.backend) i = j; g_cfg.backend = order[(i + d + 4) % 4]; }});
    items.push_back({"Anti-aliasing (restart)", [&]() { return std::string(g_cfg.msaa > 1 ? "4x MSAA" : "Off"); },
        [&](int) { g_cfg.msaa = g_cfg.msaa > 1 ? 1 : 4; }});
    items.push_back({"Widescreen game fixes (restart)", [&]() { return std::string(g_cfg.ws_fix ? "On" : "Off"); }, [&](int) { g_cfg.ws_fix = !g_cfg.ws_fix; }});
    items.push_back({"Widescreen pop-in fix (experimental, restart)", [&]() { return std::string(g_cfg.ws_cull ? "On (can break games)" : "Off"); }, [&](int) { g_cfg.ws_cull = !g_cfg.ws_cull; }});
    items.push_back({"FPS counter", [&]() { return std::string(g_cfg.show_fps ? "On" : "Off"); }, [&](int) { g_cfg.show_fps = !g_cfg.show_fps; }});
    items.push_back({"Frame generation", [&]() {   /* T99z57 gc2pc_framegen: gc2pc's own (in the renderer), live */
        if (!g_cfg.dlss.frame_gen) return std::string("Off");
        int st = 0, why = 0; gc2pc_fg_get(nullptr, nullptr, &st, &why);
        char b[160];
        if (st == 1) snprintf(b, sizeof b, "On (2x: %.0f FPS shown)", g_fg_shown_fps);
        else if (st == 2 && why == 1) snprintf(b, sizeof b, "On - paused: the display (%.0f Hz) cannot show 2x the game's frame rate", display_hz());
        else if (st == 2 && why == 2) snprintf(b, sizeof b, "On - paused: the game is below 20 FPS");
        else if (st == 3) snprintf(b, sizeof b, "On - not available (GC2PC_NO_FRAMEGEN, or see the game's log)");
        else snprintf(b, sizeof b, "On");
        return std::string(b); },
        [&](int) { g_cfg.dlss.frame_gen = !g_cfg.dlss.frame_gen; }});
    items.push_back({"Rumble", [&]() { return std::string(g_cfg.rumble ? "On" : "Off"); }, [&](int) { g_cfg.rumble = !g_cfg.rumble; }});
    items.push_back({"DualSense trigger click", [&]() { static const char* n[4] = {"Off", "Light", "Medium", "Strong"}; return std::string(n[g_cfg.trigger_feel & 3]); },   /* T99z96 */
        [&](int d) { g_cfg.trigger_feel = (g_cfg.trigger_feel + (d < 0 ? 3 : 1)) % 4; }});
    items.push_back({"DualSense rumble in triggers", [&]() { return std::string(g_cfg.trigger_rumble ? "On" : "Off"); }, [&](int) { g_cfg.trigger_rumble = !g_cfg.trigger_rumble; }});
    items.push_back({"Controller (port 1)", [&]() {
        if (g_cfg.input_mode == 1) return std::string("Keyboard only");
        u32 n = PADCount(); if (!n) return std::string("Keyboard (no controller detected)");
        s32 idx = PADGetIndexForPort(0); const char* nm = idx >= 0 ? PADGetNameForControllerIndex((u32)idx) : nullptr;
        return std::string(nm ? nm : "unassigned") + " + keyboard"; },
        [&](int d) {   /* cycle: keyboard only -> controller 1 -> controller 2 ... */
            u32 n = PADCount(); s32 cur = g_cfg.input_mode == 1 ? -1 : PADGetIndexForPort(0);
            int total = (int)n + 1, pos = ((int)cur + 1 + (d < 0 ? total - 1 : 1)) % total;
            if (pos == 0) g_cfg.input_mode = 1; else { g_cfg.input_mode = 0; g_cfg.pad_assign[0] = pos - 1; PADSetPortForIndex((u32)(pos - 1), 0); } }});
    for (int port = 1; port < 4; port++)   /* T62: ports 2-4 for multiplayer: Auto -> None -> controller 1 -> controller 2 ... */
        items.push_back({"Controller (port " + std::to_string(port + 1) + ")", [port]() {
            int a = g_cfg.pad_assign[port]; s32 ix = PADGetIndexForPort((u32)port);
            const char* nm = ix >= 0 ? PADGetNameForControllerIndex((u32)ix) : nullptr;
            std::string cur = nm ? std::string(nm) : std::string("no controller");
            if (a == -2) return "Auto: " + cur; if (a == -1) return std::string("None");
            return "Controller " + std::to_string(a + 1) + ": " + cur; },
            [port](int d) {
                int n = (int)PADCount(), total = n + 2, pos = g_cfg.pad_assign[port] + 2;   /* 0 auto, 1 none, 2.. controllers */
                if (pos < 0 || pos >= total) pos = 0;
                pos = (pos + (d < 0 ? total - 1 : 1)) % total; g_cfg.pad_assign[port] = pos - 2; assign_ports(true); }});
    items.push_back({"DLSS Settings", [&]() {   /* T99z49 gc2pc_dlss: opens the DLSS sub-menu */
        const int st = gc2pc_dlss_state();
        if (st == 1) return std::string(g_cfg.dlss.neural && gc2pc_dlss_nr_avail() == 1 ? "DLSS 5 on, neural rendering on  (open)" : "DLSS 5 on  (open)");
        if (st == 5) return std::string("stopped after a GPU error - restart  (open)");   /* T99z56 */
        return std::string(g_cfg.dlss.on ? "on after a restart  (open)" : "Off  (open)"); },
        [&](int) { g_menu_page = 2; g_menu_sel = 0; }});
    items.push_back({"Keyboard controls", [&]() { return std::string("A = ") + kb_name(g_cfg.kb[KB_A]) + ", B = " + kb_name(g_cfg.kb[KB_B]) + " ...  (edit)"; },
        [&](int) { g_menu_page = 1; g_menu_sel = 0; }});
    items.push_back({"RetroAchievements", [&]() { std::string st = gc2pc_ra_status(); if (st.size() > 46) st = st.substr(0, 43) + "..."; return st + "  (open)"; },   /* T99z98 */
        [&](int) { g_menu_page = 3; g_menu_sel = 0; }});
    const bool dirty = cfg_sig(false) != g_sig_saved;
    items.push_back({dirty ? "Apply & Save  *" : "Apply & Save", [&]() { return std::string(dirty ? "changes pending" : "nothing to save"); },
        [&](int) { if (!dirty) return; save_ini(); g_sig_saved = cfg_sig(false); if (cfg_sig(true) != g_sig_boot_restart) { g_restart_prompt = true; g_menu_sel = 0; } }});
    items.push_back({"Close menu", [&]() { return std::string(dirty ? "(unsaved changes are kept for this session only)" : ""); }, [&](int) { menu_close(); }});
    items.push_back({"Restart game", [&]() { return std::string(restart_needed() ? "** restart needed for the current settings **" : "saves settings, then relaunches"); }, [&](int) { do_restart(); }});
    if (resetsys_on())   /* T99z82 */
        items.push_back({"Reset System", [&]() { return std::string("back to the GameCube Menu"); }, [&](int) { g_reset_prompt = true; g_reset_failed = false; g_menu_sel = 1; }});
    items.push_back({"Close game", [&]() { return std::string(""); }, [&](int) { g_quit_prompt = true; g_menu_sel = 1; }});
    if (g_menu_page == 1) {   /* keyboard controls: pick a row, press A/Enter, then press the key to use (Esc / B cancels) */
        items.clear();
        for (int i = 0; i < KB_COUNT; i++)
            items.push_back({k_kb_label[i], [&, i]() { return g_kb_capture == i ? std::string("press a key...  (Esc cancels)") : kb_name(g_cfg.kb[i]); },
                [&, i](int d) { if (d > 0) g_kb_capture = i; else g_cfg.kb[i] = SDL_SCANCODE_UNKNOWN; }});
        items.push_back({"Reset to defaults", [&]() { return std::string(""); }, [&](int) { for (int i = 0; i < KB_COUNT; i++) g_cfg.kb[i] = k_kb_default[i]; }});
        items.push_back({dirty ? "Apply & Save  *" : "Apply & Save", [&]() { return std::string(dirty ? "changes pending" : "nothing to save"); },
            [&](int) { if (dirty) { save_ini(); g_sig_saved = cfg_sig(false); } }});
        items.push_back({"Back", [&]() { return std::string(""); }, [&](int) { g_menu_page = 0; g_menu_sel = 0; }});
    } else
    if (g_menu_page == 2) {   /* T99z49 gc2pc_dlss: DLSS Settings (the AiO swapper's compact overlay: Feeder + RenoDX DLSS5 settings) */
        items.clear();
        Gc2pcDlss& d = g_cfg.dlss; const int st = gc2pc_dlss_state(); const bool run = st == 1;
        auto clampf = [](float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; };
        auto num = [](float v) { char b[16]; snprintf(b, sizeof b, "%.2f", v); return std::string(b); };
        items.push_back({"Status", [st]() {
            return std::string(st == 1 ? (gc2pc_dlss_live_level() >= 2 ? "running (Direct3D 11), all settings live"
                                          : gc2pc_dlss_live_level() == 1 ? "running (Direct3D 11); unknown RenoDX build: only Lighting on/off is live"
                                          : "running (Direct3D 11), add-ons loading...")
                             : st == 2 ? "DLSS files missing in this game's folder (run DLSS Setup, or convert again)"
                             : st == 3 ? "ReShade could not be loaded (see the game's log)"
                             : st == 4 ? "turned off (GC2PC_NO_DLSS)"
                             : st == 5 ? "STOPPED after a GPU error - restart the game (settings do nothing until then)" : "off"); },
            [](int) {}});
        items.push_back({"DLSS (restart)", [&d, st]() {
            if (d.on && st == 2) return std::string("On  (files missing)");
            return std::string(d.on ? "On" : "Off"); },
            [&d](int) { d.on = !d.on; }});
        /* T99z50 gc2pc_dlsslive: every lighting setting goes to RenoDX at once (gc2pc_dlss_apply); "(restart to apply)" only shows
         * when this RenoDX build cannot be changed live (see the Status row) */
        auto later = [run](bool changed, int need) { return std::string(run && changed && gc2pc_dlss_live_level() < need ? "  (restart to apply)" : ""); };
        auto apply = [&d, run]() { if (run) gc2pc_dlss_apply(&d); };
        items.push_back({"Lighting (neural rendering)", [&d, run, later]() {
            static const char* nm[] = {"Off", "Default", "Cinematic", "Natural"};
            const int i = !d.neural ? 0 : d.style == 2 ? 2 : d.style == 1 ? 3 : 1;
            std::string v = nm[i];
            if (!run) return v + "  (when DLSS is on)";
            if (gc2pc_dlss_nr_avail() == 2) return std::string("not available: nvngx_dlssnr.dll is missing (README, DLSS)");   /* T99z90 */
            if (gc2pc_dlss_nr_avail() == 3) return std::string("not available: renodx-dlss5.addon64 is missing (README, DLSS)");
            return v + later(d.neural != g_dlss_boot.neural, 1) + (d.neural && d.style != g_dlss_boot.style && gc2pc_dlss_live_level() >= 1 ? later(true, 2) : std::string()); },
            [&d, apply, run](int dir) {   /* Off -> Default -> Cinematic -> Natural */
                if (run && gc2pc_dlss_nr_avail() >= 2) return;   /* T99z90: no neural-rendering files: nothing to switch */
                static const int sty[] = {-1, 0, 2, 1};
                int i = !d.neural ? 0 : d.style == 2 ? 2 : d.style == 1 ? 3 : 1;
                i = (i + (dir < 0 ? 3 : 1)) % 4;
                d.neural = i != 0; if (i) d.style = sty[i];
                apply(); }});
        items.push_back({"Lighting preset", [&d, later]() { static const char* nm[] = {"Default", "Preset #1", "Preset #2", "Preset #3"};
            return std::string(nm[d.preset < 0 || d.preset > 3 ? 0 : d.preset]) + later(d.preset != g_dlss_boot.preset, 2); },
            [&d, apply](int dir) { d.preset = (d.preset + (dir < 0 ? 3 : 1)) % 4; apply(); }});
        struct Sl { const char* label; float* v; float boot, lo, hi; };
        const Sl sl[] = {{"Overall intensity", &d.intensity, g_dlss_boot.intensity, 0.f, 2.f}, {"Global tone", &d.global_tone, g_dlss_boot.global_tone, 0.f, 2.f},
                         {"Local tone", &d.local_tone, g_dlss_boot.local_tone, 0.f, 2.f}, {"Structure", &d.structure, g_dlss_boot.structure, 0.f, 2.f},
                         {"Character/skin structure", &d.skin, g_dlss_boot.skin, -1.f, 2.f}};
        for (const Sl& x : sl) {
            float* v = x.v; const float lo = x.lo, hi = x.hi, boot = x.boot;
            items.push_back({x.label, [v, boot, num, later]() { return num(*v) + later(*v != boot, 2); },
                [v, lo, hi, clampf, apply](int dir) { *v = clampf(std::round((*v + (dir < 0 ? -0.1f : 0.1f)) * 100.f) / 100.f, lo, hi); apply(); }});
        }
        items.push_back({"Automatic character mask", [&d, later]() { return std::string(d.auto_mask ? "On" : "Off") + later(!d.auto_mask != !g_dlss_boot.auto_mask, 2); },
            [&d, apply](int) { d.auto_mask = !d.auto_mask; apply(); }});
        items.push_back({"UI correction", [&d, later]() { return std::string(d.ui_correction ? "On" : "Off") + later(!d.ui_correction != !g_dlss_boot.ui_correction, 2); },
            [&d, apply](int) { d.ui_correction = !d.ui_correction; apply(); }});
        items.push_back({"Work resolution", [&d]() { char b[48]; snprintf(b, sizeof b, "%d%%%s", d.work_res, d.work_res == 100 ? " (full)" : ""); return std::string(b); },
            [&d, run](int dir) { static const int wr[] = {50, 67, 75, 85, 100}; int i = 4; for (int j = 0; j < 5; j++) if (wr[j] <= d.work_res) i = j;
                                 i += dir < 0 ? -1 : 1; if (i < 0) i = 0; if (i > 4) i = 4; d.work_res = wr[i]; if (run) gc2pc_dlss_feed_write(&d); }});
        items.push_back({"Upscale filter", [&d]() { static const char* nm[] = {"Bilinear", "FSR 1", "DLSS SR"}; return std::string(nm[d.upscale < 0 || d.upscale > 2 ? 0 : d.upscale]) + (d.work_res >= 100 ? "  (used below 100%)" : ""); },
            [&d, run](int dir) { d.upscale = (d.upscale + (dir < 0 ? 2 : 1)) % 3; if (run) gc2pc_dlss_feed_write(&d); }});
        items.push_back({"Sharpness", [&d, num]() { return num(d.sharpness); },
            [&d, run, clampf](int dir) { d.sharpness = clampf(std::round((d.sharpness + (dir < 0 ? -0.1f : 0.1f)) * 100.f) / 100.f, 0.f, 1.f); if (run) gc2pc_dlss_feed_write(&d); }});
        items.push_back({"Reset to defaults", [&]() { return std::string("(DLSS on/off and F1 > Frame generation are kept)"); },
            [&d, run, apply](int) { const int on = d.on, fg = d.frame_gen; gc2pc_dlss_defaults(&d); d.on = on; d.frame_gen = fg; apply(); if (run) gc2pc_dlss_feed_write(&d); }});
        items.push_back({dirty ? "Apply & Save  *" : "Apply & Save", [&]() { return std::string(dirty ? "changes pending" : "nothing to save"); },
            [&](int) { if (!dirty) return; save_ini(); g_sig_saved = cfg_sig(false); if (cfg_sig(true) != g_sig_boot_restart) { g_menu_page = 0; g_restart_prompt = true; g_menu_sel = 0; } }});
        items.push_back({"Back", [&]() { return std::string(""); }, [&](int) { g_menu_page = 0; g_menu_sel = 0; }});
    } else
    if (g_menu_page == 3) {   /* T99z98 gc2pc_retroach: RetroAchievements (Casual): status, pop-ups, the game's achievements */
        items.clear();
        items.push_back({"Back", [&]() { return std::string(""); }, [&](int) { g_menu_page = 0; g_menu_sel = 0; }});
        items.push_back({"Pop-ups", [&]() { return std::string(gc2pc_ra_popups() ? "On" : "Off"); }, [&](int) { gc2pc_ra_set_popups(!gc2pc_ra_popups()); }});
        items.push_back({"RetroAchievements", [&]() { return std::string(gc2pc_ra_enabled() ? "On" : "Off (from the next start)"); }, [&](int) { gc2pc_ra_set_enabled(!gc2pc_ra_enabled()); }});
        static std::vector<Gc2pcRaRow> rows; static uint64_t rows_t = 0;
        if (SDL_GetTicks() - rows_t > 1000 || !rows_t) { rows = gc2pc_ra_rows(); rows_t = SDL_GetTicks(); }
        for (const Gc2pcRaRow& r : rows) {
            std::string lab = (r.unlocked ? "[x] " : "[ ] ") + r.title; if (lab.size() > 40) lab = lab.substr(0, 37) + "...";
            char v[64]; snprintf(v, sizeof v, "%s%s%u pts", r.unlocked ? "" : r.progress.c_str(), (!r.unlocked && !r.progress.empty()) ? ", " : "", r.points);
            items.push_back({lab, [v]() { return std::string(v); }, [](int) {}});
        }
    } else
    if (g_quit_prompt) {
        items.clear();
        items.push_back({"Close game", [&]() { return std::string("(unsaved game progress is lost)"); }, [&](int) { shutdown_and_exit("Close game (F1 menu)"); }});
        items.push_back({"Cancel", [&]() { return std::string(""); }, [&](int) { g_quit_prompt = false; g_menu_sel = 0; }});
    } else
    if (g_reset_prompt) {   /* T99z82: Reset System, Yes / No (No is chosen first) */
        items.clear();
        items.push_back({"Yes", [&]() { return std::string("(the game closes; unsaved progress is lost)"); }, [&](int) {
            if (gc2pc_spawn_menu()) shutdown_and_exit("Reset System (F1 menu): back to the GameCube Menu");
            else g_reset_failed = true; }});
        items.push_back({"No", [&]() { return std::string(""); }, [&](int) { g_reset_prompt = false; g_reset_failed = false; g_menu_sel = 0; }});
    } else
    if (g_restart_prompt) {   /* some saved settings only take effect after a restart */
        items.clear();
        items.push_back({"Restart now", [&]() { return std::string(""); }, [&](int) { g_restart_prompt = false; do_restart(); }});
        items.push_back({"Later", [&]() { return std::string(""); }, [&](int) { g_restart_prompt = false; g_menu_sel = 0; }});
    }

    const int N = (int)items.size();
    if (g_menu_sel >= N) g_menu_sel = N - 1;
    ImGuiIO& io = ImGui::GetIO();
    if (pressed & MI_UP || (!skip && ImGui::IsKeyPressed(ImGuiKey_UpArrow))) g_menu_sel = (g_menu_sel + N - 1) % N;
    if (pressed & MI_DOWN || (!skip && ImGui::IsKeyPressed(ImGuiKey_DownArrow))) g_menu_sel = (g_menu_sel + 1) % N;
    if (pressed & MI_LEFT || (!skip && ImGui::IsKeyPressed(ImGuiKey_LeftArrow))) items[(size_t)g_menu_sel].change(-1);
    if (pressed & MI_RIGHT || (!skip && ImGui::IsKeyPressed(ImGuiKey_RightArrow))) items[(size_t)g_menu_sel].change(+1);
    if (pressed & MI_OK || (!skip && ImGui::IsKeyPressed(ImGuiKey_Enter)) || (!skip && ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) items[(size_t)g_menu_sel].change(+1);
    if (!skip && ImGui::IsKeyPressed(ImGuiKey_Escape)) { if (g_menu_page != 0) { g_menu_page = 0; g_menu_sel = 0; } else { menu_close(); return; } }
    if (!g_menu_open) return;

    float scale = io.DisplaySize.y / 540.f; if (scale < 1.5f) scale = 1.5f; if (scale > 4.f) scale = 4.f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::Begin("##ttyd_menu", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav);
    ImGui::SetWindowFontScale(scale);
    ImGui::TextColored(ImVec4(1.f, 0.85f, 0.3f, 1.f), GAME_TITLE " - Settings");
    ImGui::Separator();
    if (g_quit_prompt) { ImGui::TextColored(ImVec4(1.f, 0.6f, 0.4f, 1.f), "Close the game? Progress since your last in-game save is lost."); ImGui::Separator(); }
    if (g_reset_prompt) {   /* T99z82 */
        ImGui::TextColored(ImVec4(1.f, 0.6f, 0.4f, 1.f), "Reset the system? The game closes and the GameCube Menu starts.\nProgress since your last in-game save is lost.");
        if (g_reset_failed) ImGui::TextColored(ImVec4(1.f, 0.4f, 0.4f, 1.f), "The GameCube Menu was not found (make it with Make GameCube Menu.bat).");
        ImGui::Separator(); }
    if (g_restart_prompt) { ImGui::TextColored(ImVec4(1.f, 0.6f, 0.4f, 1.f), "Settings saved. Some changes (graphics API, widescreen game fixes,\nwidescreen pop-in fix, picture shape, audio driver, DLSS) only take effect\nafter restarting the game."); ImGui::Separator(); }
    if (g_menu_page == 2) { ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.f, 1.f), "DLSS Settings  (DLSS 5 + neural rendering, NVIDIA RTX)"); ImGui::Separator(); }
    int first = 0, last = N;   /* T99z98: the achievement list scrolls (14 rows at a time) */
    if (g_menu_page == 3) {
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.f, 1.f), "RetroAchievements  (Casual mode)");
        ImGui::TextUnformatted(gc2pc_ra_status().c_str()); ImGui::Separator();
        static int top = 0; const int shown = 14;
        if (g_menu_sel < top) top = g_menu_sel; if (g_menu_sel >= top + shown) top = g_menu_sel - shown + 1; if (top > N - shown) top = N - shown; if (top < 0) top = 0;
        first = top; last = top + shown < N ? top + shown : N;
        if (first > 0) ImGui::TextDisabled("  ... %d more above", first);
    }
    for (int i = first; i < last; i++) {
        std::string v = items[(size_t)i].value();
        char row[256]; snprintf(row, sizeof row, "%-22s %s%s%s", items[(size_t)i].label.c_str(), v.empty() ? "" : "< ", v.c_str(), v.empty() ? "" : " >");
        bool sel = i == g_menu_sel;
        if (ImGui::Selectable(row, sel) && !skip) { g_menu_sel = i; items[(size_t)i].change(+1); if (!g_menu_open) break; }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && !skip) { g_menu_sel = i; items[(size_t)i].change(-1); }
    }
    if (g_menu_open && g_menu_page == 3) {   /* T99z98: below the list, what the chosen achievement asks for */
        if (last < N) ImGui::TextDisabled("  ... %d more below", N - last);
        const int k = g_menu_sel - 3; const std::vector<Gc2pcRaRow> rows = gc2pc_ra_rows();
        if (k >= 0 && k < (int)rows.size()) { ImGui::Separator(); ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.f); ImGui::TextWrapped("%s", rows[(size_t)k].description.c_str()); ImGui::PopTextWrapPos(); }
    }
    if (g_menu_open) {
        ImGui::Separator();
        if (g_menu_page == 1) ImGui::TextDisabled("A / Enter: change key    Left: unbind    B / Esc: back");
        else if (g_menu_page == 2) ImGui::TextDisabled("D-pad: select / change    B / Esc: back    Home: ReShade's own overlay");
        else if (g_menu_page == 3) ImGui::TextDisabled("D-pad: select / change    B / Esc: back    Sign in: gc2pc launcher > RetroAchievements");
        else ImGui::TextDisabled("D-pad: select / change    A: toggle    B or L1: close  (F1 on keyboard)");
    }
    ImGui::End();
}

/* ------------------------------------------------------- presentation/pacing */
extern "C" { extern unsigned g_stat_draws, g_stat_copydisp, g_stat_copytex; extern const char* g_last_gx; }
extern "C" { void rt_report(FILE* f, const char* why); void gx_stage_report(const char* why); void gx_stage_frame_end(void); extern volatile int gc2pc_staging_full; }   /* T99t */
extern "C" unsigned long long g_stat_arrbytes;   /* T63: gx/gx_wrap.cpp */
static double g_t_int_sum, g_t_int_max, g_t_sub_sum, g_t_sub_max; static unsigned g_n_int, g_n_slow;
/* T62: where a slow frame's time goes.  "gpu wait" = aurora_begin_frame, which blocks while the GPU is still busy with earlier
 * frames (the swap chain has no free image); "retrace sleep" = the pacing sleeps; the rest of the interval is the game's own
 * code plus the GX translation on the CPU.  So a slow interval with a high gpu wait means the picture is too heavy (resolution,
 * MSAA, EFB copies); with a high "game+gx cpu" it is the CPU side. */

/* gc2pc_slowsample (T99z35, diagnostics in the normal log): when frames are slow (30 frames averaging over 50 ms apart), the log says
 * where the game was: a helper thread looks 500 times a second at the last host call the game made and the guest code that made
 * it, and the host calls made most often in those frames are counted.  Printed at most 40 times per run.
 * GC2PC_NO_SLOWSAMPLE=1: not sampled. */
#include <thread>
#include <mutex>
#include <atomic>
extern "C" { extern unsigned long long g_live_ring[256]; extern unsigned g_live_ri; 
             const char* rt_describe(unsigned a, char* buf, size_t n); }
namespace {
struct SlowSample { std::mutex m; unsigned long long key[1024]; unsigned cnt[1024]; unsigned total = 0; unsigned stale = 0, game = 0; unsigned where[8] = {}; std::vector<unsigned> prevHits; };
SlowSample g_ss; std::atomic<bool> g_ss_run{false};
void slowsample_thread() {
  unsigned lastRi = 0;
  for (;;) {
    SDL_DelayNS(2000000);
    const unsigned ri = g_live_ri; const unsigned long long e = g_live_ring[(ri - 1) & 255u];
    std::lock_guard<std::mutex> lk(g_ss.m);
    const int w = g_cs_where; g_ss.total++; g_ss.where[w & 7]++;
    if (w != 0) continue;
    g_ss.game++; if (ri == lastRi) g_ss.stale++; lastRi = ri;
    unsigned h = (unsigned)((e ^ (e >> 29)) * 0x9E3779B1u) >> 22;
    for (unsigned k = 0; k < 1024; ++k, h = (h + 1) & 1023u) {
      if (g_ss.cnt[h] && g_ss.key[h] == e) { g_ss.cnt[h]++; break; }
      if (!g_ss.cnt[h]) { g_ss.key[h] = e; g_ss.cnt[h] = 1; break; }
    }
  }
}
void slowsample_window(unsigned frame, double avgIntervalMs) {
  static int off = -1; if (off < 0) off = getenv("GC2PC_NO_SLOWSAMPLE") != NULL; if (off) return;
  if (!g_ss_run.exchange(true)) { std::thread(slowsample_thread).detach(); }
  static unsigned printed = 0;
  std::lock_guard<std::mutex> lk(g_ss.m);
  if (g_ss.prevHits.size() != g_live_n) g_ss.prevHits.assign(g_live_hits, g_live_hits + g_live_n);
  static double lim = -1; if (lim < 0) { const char* e = getenv("GC2PC_SLOWSAMPLE_MS"); lim = e ? atof(e) : 50.0; }
  if (avgIntervalMs > lim && printed < 40 && g_ss.total) {
    printed++;
    char b[160];
    const unsigned T = g_ss.total, G = g_ss.game ? g_ss.game : 1;
    fprintf(stderr, "[frame %u] slow frames (avg %.0f ms): of the game thread's time, game code %u%%  its own graphics stream %u%%  display lists %u%%  vertex arrays %u%%  audio mix %u%%  showing frames (with GPU wait) %u%%  retrace sleep %u%%\n",
            frame, avgIntervalMs, g_ss.where[0] * 100 / T, g_ss.where[1] * 100 / T, g_ss.where[6] * 100 / T, g_ss.where[5] * 100 / T, g_ss.where[4] * 100 / T, g_ss.where[2] * 100 / T, g_ss.where[3] * 100 / T);
    fprintf(stderr, "[frame %u]   in game code (%u samples, %u%% with no host call since the previous one), the last host call and the code that made it:\n", frame, g_ss.game, g_ss.stale * 100 / G);
    for (int t = 0; t < 8; ++t) {
      unsigned best = 0, bi = 0; for (unsigned k = 0; k < 1024; ++k) if (g_ss.cnt[k] > best) { best = g_ss.cnt[k]; bi = k; }
      if (!best) break;
      const unsigned long long e = g_ss.key[bi]; const unsigned id = (unsigned)(e & 0xffffffffu), lr = (unsigned)(e >> 32);
      fprintf(stderr, "[frame %u]   %3u%%  last host call %-26s from %s\n", frame, best * 100 / G, id < g_live_n ? g_live_names[id] : "?", rt_describe(lr, b, sizeof b));
      g_ss.cnt[bi] = 0;
    }
    fprintf(stderr, "[frame %u]   host calls made most in these 30 frames:", frame);
    std::vector<unsigned> d(g_live_n); for (unsigned i = 0; i < g_live_n; ++i) d[i] = g_live_hits[i] - g_ss.prevHits[i];
    for (int t = 0; t < 6; ++t) { unsigned best = 0, bi = 0; for (unsigned i = 0; i < g_live_n; ++i) if (d[i] > best) { best = d[i]; bi = i; } if (!best) break; fprintf(stderr, " %s x%u", g_live_names[bi], best); d[bi] = 0; }
    fprintf(stderr, "\n");
  }
  std::memset(g_ss.cnt, 0, sizeof g_ss.cnt); std::memset(g_ss.where, 0, sizeof g_ss.where); g_ss.total = g_ss.stale = g_ss.game = 0;
  g_ss.prevHits.assign(g_live_hits, g_live_hits + g_live_n);
}
}
static double g_t_beg_sum, g_t_beg_max; static unsigned long long g_sleep_frame_ns;
extern "C" volatile long g_heartbeat = 0;
static unsigned g_vb_since_present = 0;   /* retrace waits since the last presented frame */
extern "C" void platform_present(void) {
    struct CsPresent { unsigned long long t0 = gc2pc_now_ns(); int w0 = g_cs_where; CsPresent() { g_cs_where = 2; } ~CsPresent() { g_cs_present_ns += gc2pc_now_ns() - t0; g_cs_where = w0; } } gc2pcCsp;   /* gc2pc_cpusplit */
    if (!g_ready) return;
    g_heartbeat++;
    if (gc2pc_handoff_child_frame()) { SDL_Window* hw = aurora_get_window(); if (hw) SDL_RaiseWindow(hw); }   /* T99z62: the GameCube Menu has gone */
    /* pacing lives in one place - the retrace clock (runtime/hle/vi_dvd_pad.c): at most one frame per retrace */
    g_vb_since_present = 0;
    { static uint64_t last = 0; uint64_t n = SDL_GetTicksNS(); if (last) { double ms = (double)(n - last) / 1e6; g_t_int_sum += ms; if (ms > g_t_int_max) g_t_int_max = ms; if (ms > 25.0) g_n_slow++; g_n_int++; } last = n; }
    static unsigned frame = 0;
    if (++frame % 30 == 1) {
        { fprintf(stderr, "[frame %u] draws=%u copyDisp=%u copyTex=%u lastgx=%s  display-list arrays %.1f MB/frame\n", frame, g_stat_draws, g_stat_copydisp, g_stat_copytex, g_last_gx, g_stat_arrbytes / 30.0 / 1048576.0); g_stat_arrbytes = 0; }
        { AuroraWindowSize ws = aurora_get_window_size(); fprintf(stderr, "[frame %u] window %ux%u native_fb %ux%u render_fb %ux%u render_scale=%g\n", frame, ws.width, ws.height, ws.native_fb_width, ws.native_fb_height, ws.fb_width, ws.fb_height, g_cfg.render_scale); }
        fprintf(stderr, "[frame %u] timing: game+present interval avg %.1f ms (max %.1f, >25ms: %u of %u)  render submit avg %.1f ms (max %.1f)\n", frame,
                g_n_int ? g_t_int_sum / g_n_int : 0.0, g_t_int_max, g_n_slow, g_n_int, g_n_int ? g_t_sub_sum / g_n_int : 0.0, g_t_sub_max);
        if (g_n_int) { double iv = g_t_int_sum / g_n_int, gw = g_t_beg_sum / g_n_int, sl = (double)g_sleep_frame_ns / 1e6 / g_n_int, sb = g_t_sub_sum / g_n_int;
            fprintf(stderr, "[frame %u] frame time split (avg ms): gpu+vsync wait %.1f (max %.1f)  retrace sleep %.1f  render submit %.1f  game+gx cpu %.1f\n", frame, gw, g_t_beg_max, sl, sb, iv - gw - sl - sb > 0 ? iv - gw - sl - sb : 0.0); }
        {   /* gc2pc_cpusplit (T99z35) */
          fprintf(stderr, "[frame %u] cpu split (avg ms per frame): game's own graphics stream %.1f (vertex arrays %.1f)  audio mix %.1f\n", frame, g_cs_fifo_ns / 30.0 / 1e6, g_cs_arr_ns / 30.0 / 1e6, g_cs_dsp_ns / 30.0 / 1e6);
          g_cs_fifo_ns = g_cs_arr_ns = g_cs_dsp_ns = 0; }
        slowsample_window(frame, g_n_int ? g_t_int_sum / g_n_int : 0.0);   /* gc2pc_slowsample (T99z35) */
        g_t_beg_sum = g_t_beg_max = 0; g_sleep_frame_ns = 0;
        g_t_int_sum = g_t_int_max = g_t_sub_sum = g_t_sub_max = 0; g_n_int = g_n_slow = 0;
        fprintf(stderr, "[frame %u] game polled the pad %u times and waited for retrace %u times in the last 30 presented frames\n", frame, g_pad_reads, g_vblanks); g_pad_reads = g_vblanks = 0;
        /* T99t: a picture that stays black or frozen: at most one draw per frame through GXBegin for 10 s (and again at 60 s):
         * where every guest thread is and the last host calls (games whose own GX library writes the GPU directly also show here) */
        { static unsigned low = 0; if (g_stat_draws <= 30) { if (++low == 20 || low == 120) { char w[200];
              snprintf(w, sizeof w, "the game has drawn at most one thing per frame through GXBegin for %u seconds (black or frozen picture?): where it is now", low / 2);
              rt_report(stderr, w); } } else low = 0; }
        g_stat_draws = g_stat_copydisp = g_stat_copytex = 0;
    }
    /* T99t: the renderer's upload buffer filled in this frame and no GX call came to finish the frame early (gx_wrap.cpp) */
    if (gc2pc_staging_full) gx_stage_report("the renderer's upload buffer filled during this frame with no GX call to finish it early");
    gx_stage_frame_end();
    uint64_t t0 = SDL_GetTicksNS();
    gx_end_pending();
    if (g_gx_trace == 2) { ttyd_trace_frame_end(); g_gx_trace = 3; }      /* one full frame recorded */
    { /* GC2PC_TRACE_FRAMES="300,600": record those frames as F12 would (diagnostics without a keyboard) */
        static const char* tf = getenv("GC2PC_TRACE_FRAMES"); static unsigned fno;
        fno++;
        if (tf && g_gx_trace == 0) for (const char* p = tf; *p; ) { unsigned v = (unsigned)strtoul(p, (char**)&p, 10); if (v == fno) g_gx_trace = 1; while (*p == ',') p++; if (!v) break; }
    }
    menu_frame();
    aurora_end_frame();
    { double ms = (double)(SDL_GetTicksNS() - t0) / 1e6; g_t_sub_sum += ms; if (ms > g_t_sub_max) g_t_sub_max = ms; }
    handle_events();
    while (g_paused) { SDL_Delay(16); handle_events(); gc2pc_ra_idle(); }   /* T99z98: RetroAchievements keeps the session alive */
    { static int done = 0; static uint64_t s0 = 0; if (!s0) s0 = SDL_GetTicks();   /* T99z67: when the start-up pipeline rebuild is done (see gc2pc_warmshaders) */
      if (!done) { const AuroraStats* s = aurora_get_stats(); if (s && s->queuedPipelines == 0 && SDL_GetTicks() - s0 > 500) { done = 1;
          fprintf(stderr, "[render] T99z67: the pipelines from earlier runs are ready %.1f s after the start (%u built so far)\n", (double)(SDL_GetTicks() - s0) / 1000.0, s->createdPipelines); } } }
    { const AuroraStats* st0 = aurora_get_stats(); const uint32_t q0 = st0 ? st0->queuedPipelines : 0, c0 = st0 ? st0->createdPipelines : 0;
      uint64_t b0 = SDL_GetTicksNS(); g_render_wait_ok = 1; bool began = aurora_begin_frame();
      /* T99z19 gc2pc_beginretry (Zelda: Collector's Edition NES games: the game closed; in the rig the renderer's command thread
       * crashed on draws "outside a frame").  aurora_begin_frame() can refuse to start a frame (no free upload buffer while the GPU is
       * still busy with earlier frames, a surface being recreated).  The return value was ignored: every GX call of that frame then
       * reached the renderer with no frame open - draws were lost and a texture copy or viewport crashed it.  Now it is asked again
       * (1 ms apart, window events handled) until it starts a frame, for up to 2 s.  GC2PC_NO_BEGINRETRY=1: as before. */
      { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_BEGINRETRY") != NULL;
        if (!began && !off) { static unsigned nl; unsigned tries = 0;
          while (!began && tries < 2000) { SDL_Delay(1); handle_events(); began = aurora_begin_frame(); tries++; }
          if (nl++ < 5) fprintf(g_log ? g_log : stderr, "[render] T99z19: the renderer could not start a frame at once: %s after %u ms\n", began ? "started" : "still not started", tries); } }
      g_render_wait_ok = 0;
      double ms = (double)(SDL_GetTicksNS() - b0) / 1e6; g_t_beg_sum += ms; if (ms > g_t_beg_max) g_t_beg_max = ms;
      /* T99y: what a long wait was made of (shader pipelines queued / built during it), first 20 */
      if (ms > 150.0) { static unsigned nl; const AuroraStats* st = aurora_get_stats();
        if (nl++ < 20 && st) fprintf(stderr, "[render] T99y: the renderer kept the game waiting %.0f ms at frame start (pipelines waiting to be built %u -> %u, built during the wait %u)\n", ms, q0, st->queuedPipelines, st->createdPipelines - c0); } }
}

extern "C" void rt_tb_virtual_frame(uint64_t ticks_per_frame, double speed);
extern "C" { volatile unsigned long long g_prof_sleep_ns = 0; }   /* GC2PC_PROF: time slept for retraces (runtime/hle/thread.c) */
/* Fast-forward lasts only while Tab is really held down in this window.  Alt+Tab to another window delivered the Tab
 * press but not its release, so the game stayed at 4x speed (Test 13: Billy Hatcher and DBZ presenting every 7 ms,
 * Billy's story intro never finishing, 2-3 fps in Forest Village). */
static void fast_check(void) {
    if (!g_fast) return;
    const bool* ks = SDL_GetKeyboardState(nullptr);
    SDL_Window* fw = SDL_GetKeyboardFocus();
    if (!ks || !ks[SDL_SCANCODE_TAB] || !fw) { g_fast = false; fprintf(g_log ? g_log : stderr, "[ttyd] fast-forward off (Tab released / window lost focus)\n"); }
}
extern "C" double platform_retrace_hz(void) {   /* the game's logic advances once per retrace: (fps cap x speed) keeps game speed right on any display */
    fast_check();
    double hz = (g_cfg.fps <= 30 ? 30.0 : 59.94) * (g_fast ? g_cfg.fast_speed : g_cfg.speed);
    return hz < 1.0 ? 1.0 : hz;
}
extern "C" void platform_sleep_ns(uint64_t ns) { const int w0 = g_cs_where; g_cs_where = 3; SDL_DelayPrecise(ns); g_cs_where = w0; g_prof_sleep_ns += ns; g_sleep_frame_ns += ns; }
extern "C" void platform_wait_vblank(void) {   /* a retrace happened (the clock is in vi_dvd_pad.c; nothing sleeps here) */
    if (!g_ready) return;
    gc2pc_ra_frame();   /* T99z98 gc2pc_retroach: the achievements are checked against the game's memory once per retrace */
    g_vblanks++; g_vb_since_present++;
    double base = g_cfg.fps <= 30 ? 30.0 : 59.94;
    rt_tb_virtual_frame((uint64_t)(40500000.0 / base), g_fast ? g_cfg.fast_speed : g_cfg.speed);
}

/* ------------------------------------------------------------------- audio */
static SDL_AudioStream* g_audio = nullptr;
static bool g_audio_tried = false;
static std::vector<std::pair<SDL_AudioDeviceID, std::string>> g_adevs;
static int g_adev_sel = -1;      /* -1 = Windows default output */
static bool contains_ci(std::string a, std::string b) {
    for (auto& ch : a) ch = (char)tolower((unsigned char)ch); for (auto& ch : b) ch = (char)tolower((unsigned char)ch);
    return a.find(b) != std::string::npos;
}
static void audio_refresh_devices() {
    g_adevs.clear(); int n = 0; SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n);
    for (int i = 0; ids && i < n; i++) { const char* nm = SDL_GetAudioDeviceName(ids[i]); if (nm) g_adevs.push_back({ids[i], nm}); }
    SDL_free(ids);
}
static bool g_beep_on_open = false;   /* only when the user switches device in the F1 menu */
static bool audio_start_stream(SDL_AudioDeviceID dev) {
    if (g_audio) { SDL_DestroyAudioStream(g_audio); g_audio = nullptr; }
    SDL_AudioSpec spec; spec.format = SDL_AUDIO_S16; spec.channels = 2; spec.freq = 32000;
    g_audio = SDL_OpenAudioDeviceStream(dev, &spec, nullptr, nullptr);
    if (!g_audio) { fprintf(stderr, "[ttyd] cannot open audio device: %s\n", SDL_GetError()); fprintf(g_log ? g_log : stderr, "[ttyd] cannot open audio device: %s\n", SDL_GetError()); return false; }
    SDL_ResumeAudioStreamDevice(g_audio);
    SDL_AudioDeviceID d = SDL_GetAudioStreamDevice(g_audio);
    SDL_AudioSpec ds; int fr = 0; bool ok = SDL_GetAudioDeviceFormat(d, &ds, &fr);
    const char* nm = SDL_GetAudioDeviceName(d);
    fprintf(stderr, "[ttyd] audio driver %s, device format %s: %d Hz, %d ch, buffer %d frames, paused=%d\n", SDL_GetCurrentAudioDriver(), ok ? "ok" : "unknown", ds.freq, ds.channels, fr, (int)SDL_AudioDevicePaused(d));
    fprintf(stderr, "[ttyd] audio output: %s\n", nm ? nm : "(unknown)");
    if (g_log) { fprintf(g_log, "[ttyd] audio output: %s\n", nm ? nm : "(unknown)"); fflush(g_log); }
    if (g_beep_on_open) {
        /* short beep: confirms the chosen device is audible independent of the game */
    static int16_t beep[2 * 10666]; for (int i = 0; i < 10666; i++) { float t = (float)i / 32000.f, e = i < 800 ? i / 800.f : (i > 10666 - 800 ? (10666 - i) / 800.f : 1.f);
        beep[2 * i] = beep[2 * i + 1] = (int16_t)(sinf(6.2831853f * 660.f * t) * 6000.f * e * g_cfg.volume); }
    if (!SDL_PutAudioStreamData(g_audio, beep, (int)sizeof beep)) fprintf(stderr, "[ttyd] beep failed: %s\n", SDL_GetError());
    }
    return true;
}
static void audio_open() {
    g_audio_tried = true;
    if (!g_cfg.audio) return;
    if (g_cfg.audio_driver[0]) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, g_cfg.audio_driver);
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { fprintf(g_log ? g_log : stderr, "[ttyd] audio init failed: %s\n", SDL_GetError()); return; }
    audio_refresh_devices();
    for (size_t i = 0; i < g_adevs.size(); i++) {
        fprintf(stderr, "[ttyd] audio device %d: %s\n", (int)i, g_adevs[i].second.c_str());
        if (g_adev_sel < 0 && g_cfg.audio_device[0] && contains_ci(g_adevs[i].second, g_cfg.audio_device)) g_adev_sel = (int)i;
    }
    audio_start_stream(g_adev_sel >= 0 ? g_adevs[g_adev_sel].first : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
}
/* F1 menu: -1 = Windows default, 0..n-1 = a specific output; switching re-opens the stream live (and beeps) */
static int audio_dev_count() { if (!g_audio_tried) audio_open(); return (int)g_adevs.size(); }
static std::string audio_dev_label() {
    audio_dev_count();
    if (!g_cfg.audio) return "Audio off";
    if (g_adev_sel < 0 || g_adev_sel >= (int)g_adevs.size()) return "Windows default";
    return g_adevs[g_adev_sel].second;
}
static void audio_dev_step(int d) {
    int n = audio_dev_count(); if (n <= 0) return;
    int s = g_adev_sel + (d < 0 ? -1 : 1); if (s < -1) s = n - 1; if (s >= n) s = -1;
    g_adev_sel = s; audio_refresh_devices();
    if (s >= (int)g_adevs.size()) { g_adev_sel = -1; s = -1; }
    snprintf(g_cfg.audio_device, sizeof g_cfg.audio_device, "%s", s < 0 ? "" : g_adevs[s].second.c_str());
    g_beep_on_open = true; audio_start_stream(s < 0 ? SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK : g_adevs[s].first); g_beep_on_open = false;
}
extern "C" void platform_audio_push(const int16_t* lr, int frames) {
    if (!g_audio_tried) audio_open();
    if (!g_audio) return;
    static int16_t tmp[4096];
    float v = g_cfg.volume < 0.f ? 0.f : (g_cfg.volume > 1.f ? 1.f : g_cfg.volume);
    if (g_paused) v = 0.f;
    int n = frames * 2; if (n > 4096) n = 4096;
    for (int i = 0; i < n; i++) tmp[i] = (int16_t)((float)lr[i] * v);
    if (!SDL_PutAudioStreamData(g_audio, tmp, n * (int)sizeof(int16_t))) { static int nf = 0; if (nf++ < 5) fprintf(stderr, "[ttyd] audio push failed: %s\n", SDL_GetError()); }
}
extern "C" int platform_audio_queued(void) {
    if (!g_audio_tried) audio_open();
    if (!g_audio) return -1;
    int q = SDL_GetAudioStreamQueued(g_audio) / 4;
    static Uint64 nextlog = 0; static int nlog = 0; Uint64 t = SDL_GetTicks();
    if (nlog < 8 && t >= nextlog) { nextlog = t + 3000; nlog++; fprintf(stderr, "[ttyd] audio stream: %d frames queued, device paused=%d\n", q, (int)SDL_AudioDevicePaused(SDL_GetAudioStreamDevice(g_audio))); }
    return q;
}

/* ------------------------------------------------------------------- input */
static PADStatus g_pad[4];
/* Keyboard play is done here (not with Aurora's key bindings) so every key comes from the user's map (g_cfg.kb, F1 menu
 * "Keyboard controls"): the keyboard is controller 1 when no controller is connected or "Keyboard only" is chosen, and
 * works alongside a controller otherwise. */
static void install_keyboard_bindings() { PADSetKeyboardActive(0, FALSE); }
static bool g_pad_inited = false;
extern "C" void platform_pad_init(void) { if (g_pad_inited) return; g_pad_inited = true; PADInit(); install_keyboard_bindings(); }
static bool kb_down(const bool* ks, int k) { return ks && k > SDL_SCANCODE_UNKNOWN && k < SDL_SCANCODE_COUNT && ks[k]; }
static void apply_keyboard(PADStatus& s) {
    const bool* ks = SDL_GetKeyboardState(nullptr); if (!ks) return;
    static const u16 bit[KB_COUNT] = {PAD_BUTTON_A, PAD_BUTTON_B, PAD_BUTTON_X, PAD_BUTTON_Y, PAD_BUTTON_START, PAD_TRIGGER_Z, PAD_TRIGGER_L, PAD_TRIGGER_R,
                                      PAD_BUTTON_UP, PAD_BUTTON_DOWN, PAD_BUTTON_LEFT, PAD_BUTTON_RIGHT};
    for (int i = KB_A; i <= KB_DRIGHT; i++) if (kb_down(ks, g_cfg.kb[i])) s.button |= bit[i];
    if (kb_down(ks, g_cfg.kb[KB_L])) s.triggerLeft = 255;
    if (kb_down(ks, g_cfg.kb[KB_R])) s.triggerRight = 255;
    {   /* stick keys -> left stick: instant on/off, opposite keys cancel, diagonals normalised */
        /* Some remote-desktop / flaky keyboards report a held key as rapid release+press pairs (on 3 frames, off 3, ...), which the
         * game reads as separate taps ("sliding").  If a key is released and pressed again within 150 ms we treat that as chatter and
         * bridge releases shorter than kb_latch_ms until the key has been stable for half a second.  A normal release stays instant. */
        const int dir[4] = {g_cfg.kb[KB_SRIGHT], g_cfg.kb[KB_SLEFT], g_cfg.kb[KB_SUP], g_cfg.kb[KB_SDOWN]};
        static bool prev[4]; static uint64_t fell[4], chatter_until[4], last_down[4];
        const uint64_t bridge = (uint64_t)(g_cfg.kb_latch_ms < 0 ? 0 : g_cfg.kb_latch_ms) * 1000000ull;
        uint64_t tnow = SDL_GetTicksNS(); bool h[4];
        for (int i = 0; i < 4; i++) {
            bool raw = kb_down(ks, dir[i]);
            if (raw && !prev[i] && fell[i] && tnow - fell[i] < 150000000ull) chatter_until[i] = tnow + 500000000ull;
            if (!raw && prev[i]) fell[i] = tnow;
            if (raw) last_down[i] = tnow;
            prev[i] = raw;
            h[i] = raw || (last_down[i] && tnow - last_down[i] < (tnow < chatter_until[i] ? bridge : 40000000ull));   /* always bridge 1-2 frame dropouts */
        }
        int kx = (h[0] ? 1 : 0) - (h[1] ? 1 : 0), ky = (h[2] ? 1 : 0) - (h[3] ? 1 : 0);
        if (kx || ky) { float m = (kx && ky) ? 0.7071f : 1.f; s.stickX = (s8)(kx * 100 * m + (kx ? (kx > 0 ? 0.5f : -0.5f) : 0)); s.stickY = (s8)(ky * 100 * m + (ky ? (ky > 0 ? 0.5f : -0.5f) : 0)); }
    }
    {   /* C-stick keys */
        int cx = (kb_down(ks, g_cfg.kb[KB_CRIGHT]) ? 1 : 0) - (kb_down(ks, g_cfg.kb[KB_CLEFT]) ? 1 : 0);
        int cy = (kb_down(ks, g_cfg.kb[KB_CUP]) ? 1 : 0) - (kb_down(ks, g_cfg.kb[KB_CDOWN]) ? 1 : 0);
        if (cx) s.substickX = (s8)(cx * 100); if (cy) s.substickY = (s8)(cy * 100);
    }
}
/* T99z97 gc2pc_pads (GC2PC_NO_PADPROFILE=1: off): controllers remembered across games, in controllers.ini in the gc2pc folder
 * (the GameCube Menu's Launcher Settings > Controllers and the gc2pc launcher's "Controllers" window edit it).
 *  - Each controller is known by its kind (vendor and product) and a hash of its serial number when it has one (two DualSenses
 *    are told apart), else by SDL's GUID.  The serial itself is never written.
 *  - Who is player 1: a port set to "Auto" gets, in order, the controller chosen for that player in Controllers (if connected),
 *    then the connected controllers by when they were last used to play (most recent first), then those never used, in the
 *    order they were connected.  So one controller is player 1; with several, player 1 is the one you played with last.
 *    A controller picked for a port in the game's own F1 menu still wins.  "Used" = a button or a stick moved during play.
 *  - Guided stick calibration (centre at rest, dead zone from the rest noise, full range from rolling the stick): the game reads
 *    a calibrated controller's sticks from SDL through it, scaled like Aurora's (full deflection = 127), round dead zone.
 *  - Light colour of controllers with a colour light bar (PlayStation 4 / 5): the game's own choice (its .ini controller_light =
 *    default / off / RRGGBB), else the default colour in controllers.ini (light_default), applied to each assigned controller. */
#include <ctime>
#include <mutex>
#include <filesystem>
namespace pads {
struct Cal { bool on = false; float cx = 0, cy = 0, xn = 1, xp = 1, yn = 1, yp = 1, dz = 0.1f; };   /* raw SDL units; dz of the normalised radius */
struct Prof { std::string key, name; long long last = 0; Cal st[2]; bool cal_dirty = false; };
std::recursive_mutex g_mx;
std::vector<Prof> g_prof;
std::string g_light_default = "off", g_player[4] = {"auto", "auto", "auto", "auto"};
bool g_light_dirty = false, g_player_dirty[4] = {}, g_last_dirty = false, g_loaded = false;
int g_ver = 1;   /* bumped by every change of the settings: the ports are dealt out again */
Uint64 g_save_t = 0;
bool on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_PADPROFILE") == NULL; return v != 0; }
std::string path() {
    namespace fs = std::filesystem; std::error_code ec; const fs::path here = fs::current_path(ec);
    if (fs::exists(here / "GameCube_Menu_tools.ps1", ec)) return (here / "controllers.ini").string();
    const fs::path up = here.parent_path().parent_path();
    if (fs::exists(up / "GameCube_Menu_tools.ps1", ec)) return (up / "controllers.ini").string();
    return (here / "controllers.ini").string();
}
std::string trim_s(std::string s) { while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0; while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++; return s.substr(i); }
Prof* find(const std::string& key) { for (auto& p : g_prof) if (p.key == key) return &p; return nullptr; }
Prof& get(const std::string& key, const char* name) { if (Prof* p = find(key)) { if (name && *name) p->name = name; return *p; }
    Prof p; p.key = key; if (name) p.name = name; g_prof.push_back(p); return g_prof.back(); }
bool parse_cal(const std::string& v, Cal& c) {
    float a[7]; if (sscanf(v.c_str(), "%f,%f,%f,%f,%f,%f,%f", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5], &a[6]) != 7) return false;
    if (a[2] < 1000 || a[3] < 1000 || a[4] < 1000 || a[5] < 1000) return false;
    c.on = true; c.cx = a[0]; c.cy = a[1]; c.xn = a[2]; c.xp = a[3]; c.yn = a[4]; c.yp = a[5]; c.dz = a[6] < 0 ? 0 : a[6] > 0.5f ? 0.5f : a[6]; return true; }
/* read controllers.ini: top keys (light_default, player1-4) and one [section] per controller */
void read_file(std::string& light, std::string player[4], std::vector<Prof>& out) {
    FILE* f = fopen(path().c_str(), "rb"); if (!f) return;
    char line[1024]; Prof* cur = nullptr;
    while (fgets(line, sizeof line, f)) {
        std::string t = trim_s(line); if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t[0] == '[') { const size_t e = t.find(']'); Prof p; p.key = t.substr(1, e == std::string::npos ? std::string::npos : e - 1); out.push_back(p); cur = &out.back(); continue; }
        const size_t eq = t.find('='); if (eq == std::string::npos) continue;
        std::string k = trim_s(t.substr(0, eq)), v = trim_s(t.substr(eq + 1)); for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
        if (!cur) { if (k == "light_default") light = v; else if (k.size() == 7 && k.rfind("player", 0) == 0 && k[6] >= '1' && k[6] <= '4') player[k[6] - '1'] = v; continue; }
        if (k == "name") cur->name = v; else if (k == "last_used") cur->last = atoll(v.c_str());
        else if (k == "stick_main") parse_cal(v, cur->st[0]); else if (k == "stick_c") parse_cal(v, cur->st[1]);
    }
    fclose(f);
}
void load() {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_loaded = true; g_prof.clear(); read_file(g_light_default, g_player, g_prof);
}
std::string cal_str(const Cal& c) { char b[200]; snprintf(b, sizeof b, "%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.3f", c.cx, c.cy, c.xn, c.xp, c.yn, c.yp, c.dz); return b; }
/* write it back: what this program changed wins, the rest comes from the file as it is now (the menu and a game may both write) */
void save() {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    std::string light = "off", player[4] = {"auto", "auto", "auto", "auto"}; std::vector<Prof> disk; read_file(light, player, disk);
    if (g_light_dirty) light = g_light_default; else g_light_default = light;
    for (int i = 0; i < 4; i++) { if (g_player_dirty[i]) player[i] = g_player[i]; else g_player[i] = player[i]; }
    for (auto& m : g_prof) {
        Prof* d = nullptr; for (auto& x : disk) if (x.key == m.key) d = &x;
        if (!d) { disk.push_back(m); continue; }
        if (!m.name.empty()) d->name = m.name;
        if (m.last > d->last) d->last = m.last; else m.last = d->last;
        if (m.cal_dirty) { d->st[0] = m.st[0]; d->st[1] = m.st[1]; } else { m.st[0] = d->st[0]; m.st[1] = d->st[1]; }
    }
    for (auto& d : disk) if (!find(d.key)) g_prof.push_back(d);
    std::string out = "; gc2pc controllers (GameCube Menu: Launcher Settings > Controllers; gc2pc launcher: Controllers).\n"
                      "; player1-4: auto, none or a controller's [key].  light_default: off or RRGGBB.  stick_*: centre x,y, range -x,+x,-y,+y, dead zone.\n";
    out += "light_default=" + light + "\n";
    for (int i = 0; i < 4; i++) out += "player" + std::to_string(i + 1) + "=" + player[i] + "\n";
    for (auto& d : disk) {
        out += "\n[" + d.key + "]\nname=" + d.name + "\nlast_used=" + std::to_string(d.last) + "\n";
        if (d.st[0].on) out += "stick_main=" + cal_str(d.st[0]) + "\n";
        if (d.st[1].on) out += "stick_c=" + cal_str(d.st[1]) + "\n";
    }
    const std::string p = path(), tmp = p + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) { fwrite(out.data(), 1, out.size(), f); fclose(f); std::error_code ec; std::filesystem::rename(tmp, p, ec);
        if (ec) { std::filesystem::remove(p, ec); std::filesystem::rename(tmp, p, ec); } }
    g_light_dirty = false; for (bool& b : g_player_dirty) b = false; g_last_dirty = false; for (auto& m : g_prof) m.cal_dirty = false;
    g_save_t = SDL_GetTicks();
}
std::string key_of(SDL_Gamepad* gp) {
    char b[96]; const Uint16 v = SDL_GetGamepadVendor(gp), pr = SDL_GetGamepadProduct(gp);
    const char* ser = SDL_GetGamepadSerial(gp);
    if (ser && *ser) { uint32_t h = 2166136261u; for (const char* c = ser; *c; c++) { h ^= (unsigned char)*c; h *= 16777619u; } snprintf(b, sizeof b, "%04x-%04x-%08x", v, pr, h); return b; }
    char g[40] = ""; SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(gp)), g, sizeof g); snprintf(b, sizeof b, "%04x-%04x-g%s", v, pr, g); return b;
}
}   // namespace pads

/* for the GameCube Menu's Controllers pages (runtime/launcher.cpp) */
int gc2pc_pads_count() { return (int)PADCount(); }
int gc2pc_pads_port_index(int port) { return (int)PADGetIndexForPort((u32)(port & 3)); }
SDL_Gamepad* gc2pc_pads_gamepad(int i) { return i >= 0 ? PADGetSDLGamepadForIndex((u32)i) : nullptr; }
std::string gc2pc_pads_key(int i) { SDL_Gamepad* gp = gc2pc_pads_gamepad(i); return gp ? pads::key_of(gp) : std::string(); }
std::string gc2pc_pads_name(const std::string& key) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load(); pads::Prof* p = pads::find(key); return p ? p->name : std::string(); }
std::string gc2pc_pads_player(int p) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load(); return pads::g_player[p & 3]; }
void gc2pc_pads_set_player(int p, const std::string& v) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load();
    pads::g_player[p & 3] = v; pads::g_player_dirty[p & 3] = true; pads::g_ver++; pads::save(); }
std::string gc2pc_pads_light_default() { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load(); return pads::g_light_default; }
void gc2pc_pads_set_light_default(const std::string& v) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load();
    pads::g_light_default = v; pads::g_light_dirty = true; pads::g_ver++; pads::save(); }
/* stick 0 main, 1 C: cal = cx, cy, range -x, +x, -y, +y, dead zone; on = false resets it */
bool gc2pc_pads_cal_get(const std::string& key, int stick, float cal[7]) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load();
    pads::Prof* p = pads::find(key); if (!p || !p->st[stick & 1].on) return false; const pads::Cal& c = p->st[stick & 1];
    cal[0] = c.cx; cal[1] = c.cy; cal[2] = c.xn; cal[3] = c.xp; cal[4] = c.yn; cal[5] = c.yp; cal[6] = c.dz; return true; }
void gc2pc_pads_cal_set(const std::string& key, const char* name, const float* main_cal, const float* c_cal) {
    std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load();
    pads::Prof& p = pads::get(key, name); const float* in[2] = {main_cal, c_cal};
    for (int s = 0; s < 2; s++) { pads::Cal c; if (in[s]) { c.on = true; c.cx = in[s][0]; c.cy = in[s][1]; c.xn = in[s][2]; c.xp = in[s][3]; c.yn = in[s][4]; c.yp = in[s][5]; c.dz = in[s][6]; } p.st[s] = c; }
    p.cal_dirty = true; pads::g_ver++; pads::save();
    fprintf(g_log ? g_log : stderr, "[pad] T99z97 gc2pc_pads: sticks of '%s' %s\n", name ? name : "?", main_cal ? "calibrated" : "calibration removed");
}
/* light colour text -> RGB; false for "off" / "default" / unknown */
bool gc2pc_pads_parse_rgb(const std::string& v, u8& r, u8& g, u8& b) {
    if (v.size() != 6) return false; unsigned x = 0; for (char ch : v) { x <<= 4; if (ch >= '0' && ch <= '9') x |= (unsigned)(ch - '0'); else if (ch >= 'a' && ch <= 'f') x |= (unsigned)(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') x |= (unsigned)(ch - 'A' + 10); else return false; }
    r = (u8)(x >> 16); g = (u8)(x >> 8); b = (u8)x; return true; }
/* show a colour on every connected controller that has a colour light now (the Controllers pages' preview) */
void gc2pc_pads_preview_light(const std::string& v) {
    u8 r, g, b; if (!gc2pc_pads_parse_rgb(v, r, g, b)) return;
    for (int i = 0; i < (int)PADCount(); i++) if (SDL_Gamepad* gp = gc2pc_pads_gamepad(i)) SDL_SetGamepadLED(gp, r, g, b);
}
static void pads_tick() {   /* once per frame: who was used to play, saved every 30 s and when the game closes */
    if (!pads::on()) return;
    std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load();
    const int n = (int)PADCount(); const long long now = (long long)time(nullptr);
    static std::unordered_map<std::string, Uint64> act_ms;   /* T99z98c: when each controller was last pressed (this session) */
    static int front_off = -1; if (front_off < 0) front_off = getenv("GC2PC_NO_PADFRONT") != NULL;
    const s32 ix0 = PADGetIndexForPort(0); std::string key0; int moved = -1;
    for (int i = 0; i < n; i++) {
        SDL_Gamepad* gp = gc2pc_pads_gamepad(i); if (!gp) continue;
        if (i == ix0) key0 = pads::key_of(gp);
        /* T99z98c gc2pc_padseen: every connected controller is written to controllers.ini at once (name only until it is used), so the
         * gc2pc launcher's Controllers window lists it (it only knows the controllers in that file) */
        if (!pads::find(pads::key_of(gp))) { pads::get(pads::key_of(gp), SDL_GetGamepadName(gp)); pads::save();
            fprintf(g_log ? g_log : stderr, "[pad] T99z98c gc2pc_padseen: '%s' added to controllers.ini\n", SDL_GetGamepadName(gp)); }
        bool act = false;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && !act; b++) if (b != SDL_GAMEPAD_BUTTON_GUIDE && SDL_GetGamepadButton(gp, (SDL_GamepadButton)b)) act = true;
        for (int a = 0; a < 4 && !act; a++) { const int v = SDL_GetGamepadAxis(gp, (SDL_GamepadAxis)a); if (v > 20000 || v < -20000) act = true; }
        if (!act) continue;
        pads::Prof& p = pads::get(pads::key_of(gp), SDL_GetGamepadName(gp));
        if (p.last != now) { p.last = now; pads::g_last_dirty = true; }
        act_ms[p.key] = SDL_GetTicks();
        if (i != ix0 && moved < 0) moved = i;
    }
    /* T99z98c gc2pc_padfront (GC2PC_NO_PADFRONT=1: off): in the GameCube Menu, player 1 ("Auto") is the controller you press.  With a
     * PS5 controller and a Steam Controller connected and never used, player 1 went to the Steam Controller (Aurora's own order), so
     * the PS5 controller's X did not open Launcher Settings.  Now pressing any controller while player 1's controller has been left
     * alone for 1.5 s makes it player 1 (the game you start from the menu then gets it first too: it was used last).  In a game the
     * ports stay as they were dealt at the start. */
    if (moved >= 0 && !front_off && hle_launcher_mode() && pads::g_player[0] == "auto" && g_cfg.pad_assign[0] == -2 && g_cfg.input_mode != 1) {
        const auto it = act_ms.find(key0);
        if (ix0 < 0 || it == act_ms.end() || SDL_GetTicks() - it->second > 1500) {
            if (SDL_Gamepad* gp = gc2pc_pads_gamepad(moved)) {
                g_pad_front = pads::key_of(gp);
                fprintf(g_log ? g_log : stderr, "[pad] T99z98c gc2pc_padfront: '%s' was pressed: it is player 1 now\n", SDL_GetGamepadName(gp));
                assign_ports(true);
            }
        }
    }
    if (pads::g_last_dirty && SDL_GetTicks() - pads::g_save_t > 30000) pads::save();
}
static void pads_flush() { if (!pads::on()) return; std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (pads::g_loaded && pads::g_last_dirty) pads::save(); }
/* a calibrated controller's sticks, read from SDL through its calibration (full deflection = 127 as Aurora, round dead zone) */
static void pads_cal_map(const pads::Cal& c, float rx, float ry, s8& ox, s8& oy) {
    const float dx = rx - c.cx, dy = ry - c.cy;
    float nx = dx >= 0 ? dx / c.xp : dx / c.xn, ny = dy >= 0 ? dy / c.yp : dy / c.yn;
    const float r = sqrtf(nx * nx + ny * ny);
    if (r <= c.dz || r <= 0.f) { ox = 0; oy = 0; return; }
    float k = (r - c.dz) / (1.f - c.dz); if (k > 1.f) k = 1.f;
    nx = nx / r * k; ny = ny / r * k;
    ox = (s8)lroundf(nx * 127.f); oy = (s8)lroundf(-ny * 127.f);   /* SDL: +y is down; GameCube: +y is up */
}
static void pads_apply_cal(int port, PADStatus& s) {
    if (!pads::on()) return;
    const s32 ix = PADGetIndexForPort((u32)port); SDL_Gamepad* gp = ix >= 0 ? gc2pc_pads_gamepad(ix) : nullptr; if (!gp) return;
    std::lock_guard<std::recursive_mutex> lk(pads::g_mx);
    const pads::Prof* p = pads::find(pads::key_of(gp)); if (!p) return;
    if (p->st[0].on) pads_cal_map(p->st[0], (float)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX), (float)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY), s.stickX, s.stickY);
    if (p->st[1].on) pads_cal_map(p->st[1], (float)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTX), (float)SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHTY), s.substickX, s.substickY);
}
/* T99z95 gc2pc_padlist (a new Steam Controller (2026) not found at all, while a DualSense is).  That controller is not an
 * XInput or a standard HID gamepad: it only speaks Valve's own HID protocol (USB cable, its 2.4 GHz receiver or Bluetooth),
 * and outside Steam it acts as a mouse and keyboard until a program turns that off.  SDL 3.4.10 (shipped with gc2pc) has
 * a driver for it, so when it is missing the log has to show where it was lost: the SDL version, every device SDL sees as
 * a joystick (and whether SDL made it a gamepad, and through which driver), and every Valve HID interface Windows lists.
 * Logged at start and whenever the number of joysticks changes (at most 12 times).  Serial numbers and device paths are
 * left out (the log may be shared).  GC2PC_NO_PADLIST=1: off. */
static void pad_list_log() {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PADLIST") != NULL;
    if (off) return;
    static unsigned calls = 0, logs = 0; static int last_n = -1;
    if (logs >= 12 || (calls++ % 60) != 0) return;
    int n = 0; SDL_JoystickID* ids = SDL_GetJoysticks(&n);
    if (n == last_n) { if (ids) SDL_free(ids); return; }
    last_n = n; logs++;
    FILE* f = g_log ? g_log : stderr;
    if (logs == 1) {
        const int v = SDL_GetVersion();
        const char* h1 = SDL_GetHint(SDL_HINT_JOYSTICK_HIDAPI); const char* h2 = SDL_GetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM);
        fprintf(f, "[pad] T99z95 gc2pc_padlist: SDL %d.%d.%d (%s), hints HIDAPI=%s HIDAPI_STEAM=%s\n", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v),
                SDL_VERSIONNUM_MICRO(v), SDL_GetRevision(), h1 ? h1 : "default", h2 ? h2 : "default");
    }
    fprintf(f, "[pad] T99z95 gc2pc_padlist: %d joystick(s) seen by SDL\n", n);
    for (int i = 0; ids && i < n; i++) {
        const SDL_JoystickID id = ids[i];
        char guid[64] = ""; SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof guid);
        const char* nm = SDL_GetJoystickNameForID(id);
        const bool gp = SDL_IsGamepad(id);
        fprintf(f, "[pad]   %d: '%s' vid %04x pid %04x, gamepad %s (type %d), joystick type %d, guid %s\n", i, nm ? nm : "?",
                SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id), gp ? "yes" : "NO", gp ? (int)SDL_GetGamepadTypeForID(id) : -1,
                (int)SDL_GetJoystickTypeForID(id), guid);
    }
    if (ids) SDL_free(ids);
    if (SDL_hid_init() == 0) {   /* Valve devices as the system lists them (0x28de): Steam Controllers, their receivers, Steam's virtual pad */
        int k = 0;
        if (SDL_hid_device_info* list = SDL_hid_enumerate(0x28de, 0)) {
            for (SDL_hid_device_info* d = list; d; d = d->next, k++) {
                char prod[64] = ""; if (d->product_string) { int j = 0; for (const wchar_t* w = d->product_string; *w && j < 63; w++) prod[j++] = (*w >= 32 && *w < 127) ? (char)*w : '?'; prod[j] = 0; }
                fprintf(f, "[pad]   Valve HID: pid %04x '%s' interface %d, usage %04x:%04x, bus %d\n", d->product_id, prod, d->interface_number,
                        d->usage_page, d->usage, (int)d->bus_type);
            }
            SDL_hid_free_enumeration(list);
        }
        if (!k) fprintf(f, "[pad]   Valve HID: none listed\n");
        SDL_hid_exit();
    } else fprintf(f, "[pad]   Valve HID: could not list (%s)\n", SDL_GetError());
    fflush(f);
}
/* T62: multiple controllers.  Aurora gives port N to the controller whose SDL player index is N, and SDL only sets that
 * index by itself for some controller types, so a second controller could stay unassigned (the game saw no controller
 * 2).  Ports set to "auto" get the connected controllers in order (explicitly assigned ones are skipped); "none" leaves
 * a port empty; a number picks that controller.  Done at start and again whenever the number of controllers changes. */
static void assign_ports(bool force) {
    pad_list_log();   /* T99z95 */
    static u32 last_n = 0xffffffffu; static std::string last_sig;
    u32 n = PADCount(); std::string sig = std::to_string(n);
    for (int p = 0; p < 4; p++) sig += "," + std::to_string(g_cfg.pad_assign[p]);
    sig += "|" + std::to_string(g_cfg.input_mode);
    if (pads::on()) { std::lock_guard<std::recursive_mutex> lk(pads::g_mx); if (!pads::g_loaded) pads::load(); sig += "|v" + std::to_string(pads::g_ver); }   /* T99z97 */
    if (!force && n == last_n && sig == last_sig) return;
    last_n = n; last_sig = sig;
    bool used[32] = {};
    auto want = [](int p) { return (p == 0 && g_cfg.input_mode == 1) ? -1 : g_cfg.pad_assign[p]; };   /* port 1 "keyboard only" takes no controller */
    for (int p = 0; p < 4; p++) { int a = want(p); if (a >= 0 && (u32)a < n && a < 32) { PADSetPortForIndex((u32)a, (u32)p); used[a] = true; } }
    /* T99z97 gc2pc_pads: "Auto" ports get the controller chosen for that player in Controllers, then the connected controllers by
     * when they were last used to play (most recent first), then the never-used ones in the order they were connected */
    std::vector<u32> order; std::vector<std::string> keys(n);
    for (u32 i = 0; i < n && i < 32; i++) order.push_back(i);
    std::string pref[4] = {"auto", "auto", "auto", "auto"};
    if (pads::on()) {
        std::lock_guard<std::recursive_mutex> lk(pads::g_mx);
        std::vector<long long> last(n, 0);
        for (u32 i = 0; i < n && i < 32; i++) { keys[i] = gc2pc_pads_key((int)i); if (const pads::Prof* p = pads::find(keys[i])) last[i] = p->last; }
        /* T99z98c: equal (for example never used): the order they were connected (SDL's instance number), not Aurora's list order */
        std::vector<Uint32> inst(n, 0xffffffffu);
        for (u32 i = 0; i < n && i < 32; i++) if (SDL_Gamepad* gp = gc2pc_pads_gamepad((int)i)) inst[i] = (Uint32)SDL_GetGamepadID(gp);
        std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return last[a] != last[b] ? last[a] > last[b] : inst[a] < inst[b]; });
        if (!g_pad_front.empty())   /* T99z98c gc2pc_padfront: the controller just pressed in the GameCube Menu goes first */
            for (size_t k = 0; k < order.size(); k++) if (keys[order[k]] == g_pad_front) { const u32 v = order[k]; order.erase(order.begin() + (long)k); order.insert(order.begin(), v); break; }
        for (int p = 0; p < 4; p++) pref[p] = pads::g_player[p];
    }
    bool done[4] = {};
    for (int p = 0; p < 4; p++) {
        if (want(p) != -2) continue;
        if (pref[p] == "none") { PADClearPort((u32)p); done[p] = true; continue; }
        if (pref[p] == "auto") continue;
        for (u32 i = 0; i < n && i < 32; i++) if (!used[i] && keys[i] == pref[p]) { PADSetPortForIndex(i, (u32)p); used[i] = true; done[p] = true; break; }
    }
    for (int p = 0; p < 4; p++) {
        int a = want(p);
        if (a == -2) {
            if (done[p]) continue;
            int pick = -1; for (u32 i : order) if (!used[i]) { pick = (int)i; break; }
            if (pick >= 0) { PADSetPortForIndex((u32)pick, (u32)p); used[pick] = true; } else PADClearPort((u32)p);
        } else if (a == -1 || (u32)a >= n) PADClearPort((u32)p);
    }
    if (pads::on()) {   /* T99z97: the light colour of PlayStation controllers: this game's choice, else the default from Controllers */
        std::string col = g_cfg.pad_light; if (col.empty() || col == "default") col = gc2pc_pads_light_default();
        u8 r, g, b;
        if (gc2pc_pads_parse_rgb(col, r, g, b)) for (int p = 0; p < 4; p++) if (PADGetIndexForPort((u32)p) >= 0) PADSetColor((u32)p, r, g, b);
    }
    for (int p = 0; p < 4; p++) { s32 ix = PADGetIndexForPort((u32)p); const char* nm = ix >= 0 ? PADGetNameForControllerIndex((u32)ix) : nullptr;
        fprintf(g_log ? g_log : stderr, "[pad] port %d: %s\n", p + 1, nm ? nm : (p == 0 ? "keyboard" : "no controller")); }
}
/* T99z96 gc2pc_dstrigger (GC2PC_NO_DSTRIGGER) and gc2pc_dstrigrumble (GC2PC_NO_DSTRIGRUMBLE): DualSense adaptive triggers.
 * A GameCube L/R trigger has soft analog travel and then a click at the bottom, where the digital L/R press happens; the port
 * counts that press at about 95% of the pull (Aurora's trigger activation zone 31150/32767).  On a DualSense (SDL gamepad type PS5,
 * USB or Bluetooth) L2/R2 now get the trigger "weapon" effect: free travel, a wall from zone 5 to zone 8 of the 10, and it gives way
 * just before the point where the full press counts, so the click is felt where the game sees it (every game; Luigi's Mansion's
 * vacuum, for example).  Strength from the F1 menu ("DualSense trigger click": Off / Light / Medium / Strong, ini trigger_feel=0-3).
 * gc2pc_dstrigrumble: while the game runs its rumble motor (PADControlMotor) and a trigger is held, that trigger vibrates too
 * (F1 "DualSense rumble in triggers", ini trigger_rumble; it follows the Rumble setting).  The effects are sent with
 * SDL_SendGamepadEffect (the DualSense output report's trigger blocks; byte layout as in SDL's testcontroller and the public
 * DualSense trigger documentation), only when they change, and turned off while the F1 menu is open and when the game closes (the
 * controller keeps an effect until told otherwise).  Other controllers are not touched.  Steam Input must be off for the port. */
namespace {
struct DS5Effects {   /* DualSense effects block as SDL takes it (SDL_hidapi_ps5.c DS5EffectsState_t) */
    Uint8 enable1, enable2, rumble_r, rumble_l, vol_headphone, vol_speaker, vol_mic, audio_enable, mic_light, audio_mute;
    Uint8 right_trigger[11], left_trigger[11];
    Uint8 unknown1[6], enable3, unknown2[2], led_anim, led_brightness, pad_lights, led_r, led_g, led_b;
};
static_assert(sizeof(DS5Effects) == 47, "DualSense effects block");
struct DsTrigState { SDL_Gamepad* gp; Uint8 r[11], l[11]; };
DsTrigState g_ds[4];
const Uint8 kTrigOff[11] = {0x05};
void ds_weapon(Uint8 out[11], int strength /* 1-8 */) {   /* mode 0x25: zone bits (start 5, end 8), strength - 1 */
    memset(out, 0, 11); const unsigned zones = (1u << 5) | (1u << 8);
    out[0] = 0x25; out[1] = (Uint8)(zones & 0xff); out[2] = (Uint8)(zones >> 8); out[3] = (Uint8)(strength - 1);
}
/* T99z99 gc2pc_dsearly (GC2PC_NO_DSEARLY=1: the T99z96 wall from zone 5): "the struggle should be much sooner; Luigi is already
 * vacuuming before I get to the resistance".  Games read the analog trigger long before the click (Luigi's Mansion's vacuum starts
 * early in the pull), and the weapon effect cannot start before zone 2.  Now: resistance from zone 1 (about 10% of the pull) to
 * zone 7, then it gives way for the last 20% where the full (digital) press is: mode 0x21 with one strength per zone
 * (bits 0-9 the zones that resist, 3 bits of strength - 1 per zone), as in the public DualSense trigger documentation. */
void ds_early(Uint8 out[11], int strength /* 1-8 */) {
    memset(out, 0, 11); unsigned active = 0; uint32_t force = 0;
    for (int i = 1; i <= 7; i++) { active |= 1u << i; force |= (uint32_t)((strength - 1) & 7) << (3 * i); }
    out[0] = 0x21; out[1] = (Uint8)(active & 0xff); out[2] = (Uint8)(active >> 8);
    out[3] = (Uint8)force; out[4] = (Uint8)(force >> 8); out[5] = (Uint8)(force >> 16); out[6] = (Uint8)(force >> 24);
}
void ds_vibrate(Uint8 out[11], int amplitude /* 1-8 */, int hz) {   /* mode 0x26: all 10 zones, 3-bit amplitude each, frequency */
    memset(out, 0, 11); unsigned active = 0x3ff; uint32_t amp = 0;
    for (int i = 0; i < 10; i++) amp |= (uint32_t)((amplitude - 1) & 7) << (3 * i);
    out[0] = 0x26; out[1] = (Uint8)(active & 0xff); out[2] = (Uint8)(active >> 8);
    out[3] = (Uint8)amp; out[4] = (Uint8)(amp >> 8); out[5] = (Uint8)(amp >> 16); out[6] = (Uint8)(amp >> 24); out[9] = (Uint8)hz;
}
void ds_send(int p, SDL_Gamepad* gp, const Uint8 r[11], const Uint8 l[11]) {
    DsTrigState& s = g_ds[p];
    if (s.gp == gp && !memcmp(s.r, r, 11) && !memcmp(s.l, l, 11)) return;
    DS5Effects e; memset(&e, 0, sizeof e);
    e.enable1 = 0x04 | 0x08;   /* right and left trigger effect */
    memcpy(e.right_trigger, r, 11); memcpy(e.left_trigger, l, 11);
    if (SDL_SendGamepadEffect(gp, &e, (int)sizeof e)) { s.gp = gp; memcpy(s.r, r, 11); memcpy(s.l, l, 11); }
    else { static unsigned nfail; if (nfail++ < 3) fprintf(g_log ? g_log : stderr, "[pad] T99z96 gc2pc_dstrigger: port %d: the DualSense took no trigger effect (%s)\n", p + 1, SDL_GetError()); s.gp = gp; memcpy(s.r, r, 11); memcpy(s.l, l, 11); }
}
}   // namespace
static void ds_triggers_update(bool off_all) {
    static int no_trig = -1, no_rum = -1;
    if (no_trig < 0) { no_trig = getenv("GC2PC_NO_DSTRIGGER") != NULL; no_rum = getenv("GC2PC_NO_DSTRIGRUMBLE") != NULL; }
    static const int kStrength[4] = {0, 2, 4, 7};
    for (int p = 0; p < 4; p++) {
        const s32 ix = PADGetIndexForPort((u32)p);
        SDL_Gamepad* gp = ix >= 0 ? PADGetSDLGamepadForIndex((u32)ix) : nullptr;
        if (g_ds[p].gp && g_ds[p].gp != gp) g_ds[p].gp = nullptr;   /* that controller left this port (or went away): forget it */
        if (!gp || SDL_GetGamepadType(gp) != SDL_GAMEPAD_TYPE_PS5) continue;
        Uint8 r[11], l[11]; memcpy(r, kTrigOff, 11); memcpy(l, kTrigOff, 11);
        if (!off_all) {
            const int st = no_trig ? 0 : kStrength[g_cfg.trigger_feel & 3];
            static int no_early = -1; if (no_early < 0) no_early = getenv("GC2PC_NO_DSEARLY") != NULL;
            if (st) { if (no_early) { ds_weapon(r, st); ds_weapon(l, st); } else { ds_early(r, st); ds_early(l, st); } }   /* T99z99 */
            if (!no_rum && g_cfg.trigger_rumble && g_cfg.rumble && g_motor_on[p]) {
                if (g_pad[p].triggerRight > 40) ds_vibrate(r, 6, 40);
                if (g_pad[p].triggerLeft > 40) ds_vibrate(l, 6, 40);
            }
        }
        if (!g_ds[p].gp && !memcmp(r, kTrigOff, 11) && !memcmp(l, kTrigOff, 11) && off_all) continue;   /* nothing was ever sent to it */
        ds_send(p, gp, r, l);
        static bool logged = false;
        if (!logged && !off_all) { logged = true; fprintf(g_log ? g_log : stderr, "[pad] T99z96 gc2pc_dstrigger: DualSense on port %d: trigger click %s, rumble in triggers %s\n", p + 1,
            (no_trig || !g_cfg.trigger_feel) ? "off" : g_cfg.trigger_feel == 1 ? "light" : g_cfg.trigger_feel == 2 ? "medium" : "strong", (no_rum || !g_cfg.trigger_rumble) ? "off" : "on"); }
    }
}
extern "C" void platform_pad_read(int port, u8 out[12]) {
    if (port == 0) g_pad_reads++;
    if (!g_pad_inited) platform_pad_init();   /* the game's own PADInit may not have been recognised (it then runs as game code) */
    if (port == 0) { if (!getenv("GC2PC_NO_PADASSIGN")) assign_ports(false); memset(g_pad, 0, sizeof g_pad); PADRead(g_pad); }
    if (port == 0) ds_triggers_update(g_menu_open);   /* T99z96 */
    if (port == 0) pads_tick();   /* T99z97 */
    if (g_menu_open) { memset(out, 0, 12); if (port) out[10] = (u8)g_pad[port].err; return; }
    PADStatus s = g_pad[port];
    if (s.err == PAD_ERR_NONE && !(port == 0 && g_cfg.input_mode == 1)) pads_apply_cal(port, s);   /* T99z97: calibrated sticks */
    if (port == 0) {
        if (g_cfg.input_mode == 1 || s.err != PAD_ERR_NONE) { memset(&s, 0, sizeof s); s.err = PAD_ERR_NONE; }   /* the keyboard is controller 1 */
        else {   /* physical face-button remap, read straight from the first SDL gamepad */
            int n = 0; SDL_JoystickID* ids = SDL_GetGamepads(&n); SDL_Gamepad* gp = (ids && n > 0) ? SDL_GetGamepadFromID(ids[0]) : nullptr;
            if (ids && n > 0 && !gp) gp = SDL_OpenGamepad(ids[0]);
            { s32 ix = PADGetIndexForPort(0); if (ix >= 0) if (SDL_Gamepad* g1 = PADGetSDLGamepadForIndex((u32)ix)) gp = g1; }   /* T62: the controller on port 1, not simply the first one SDL lists */
            if (gp) {
                static const SDL_GamepadButton phys[4] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_NORTH};
                static const u16 bits[4] = {PAD_BUTTON_A, PAD_BUTTON_B, PAD_BUTTON_X, PAD_BUTTON_Y};
                s.button &= (u16)~(PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_X | PAD_BUTTON_Y);
                for (int i = 0; i < 4; i++) if (SDL_GetGamepadButton(gp, phys[g_cfg.btn[i]])) s.button |= bits[i];
            }
            if (ids) SDL_free(ids);
        }
        apply_keyboard(s);
        if (const char* e = getenv("GC2PC_PRESS")) {   /* scripted input for diagnostics: "300:start,420:a,500:right" (presented frame : button, held 8 frames) */
            static const struct { const char* n; u16 m; } k[] = {{"start", PAD_BUTTON_START}, {"a", PAD_BUTTON_A}, {"b", PAD_BUTTON_B}, {"x", PAD_BUTTON_X}, {"y", PAD_BUTTON_Y},
                {"up", PAD_BUTTON_UP}, {"down", PAD_BUTTON_DOWN}, {"left", PAD_BUTTON_LEFT}, {"right", PAD_BUTTON_RIGHT}, {"z", PAD_TRIGGER_Z},
                {"l", PAD_TRIGGER_L}, {"r", PAD_TRIGGER_R}};   /* T99z83: l, r */
            while (*e) { long at = strtol(e, (char**)&e, 10); if (*e != ':') break; e++;
                if (e[0] == 's' && (e[1] == 'l' || e[1] == 'r' || e[1] == 'u' || e[1] == 'd') && (e[2] == ',' || e[2] == 0)) {   /* sl/sr/su/sd: main stick held 8 frames */
                    if (g_heartbeat >= at && g_heartbeat < at + 8) { if (e[1] == 'l') s.stickX = -100; if (e[1] == 'r') s.stickX = 100; if (e[1] == 'u') s.stickY = 100; if (e[1] == 'd') s.stickY = -100; }
                } else
                for (auto& q : k) if (!strncmp(e, q.n, strlen(q.n))) { if (g_heartbeat >= at && g_heartbeat < at + 8) s.button |= q.m; break; }
                e = strchr(e, ','); if (!e) break; e++; }
        }
        /* input trace: every change of the left stick, so sliding/rapid-tap problems can be read from the log */
        static int lx = 0, ly = 0; static unsigned n = 0;
        if ((s.stickX != lx || s.stickY != ly) && n < 600) { n++; fprintf(stderr, "[pad] present#%ld stick %d,%d buttons %04x\n", (long)g_heartbeat, (int)s.stickX, (int)s.stickY, (unsigned)s.button); }
        lx = s.stickX; ly = s.stickY;
        /* button trace: every change of the buttons controller 1 reports, and where it came from (the pad itself or the keyboard),
         * so a game that "presses Start by itself" can be traced from the log (gc2pc_btnlog) */
        static u16 lb = 0; static unsigned nb = 0;
        if (s.button != lb && nb < 400) { nb++; fprintf(stderr, "[pad] present#%ld buttons %04x -> %04x (pad %04x, err %d, mode %d, triggers %d/%d)\n", (long)g_heartbeat, (unsigned)lb, (unsigned)s.button, (unsigned)g_pad[0].button, (int)g_pad[0].err, g_cfg.input_mode, (int)s.triggerLeft, (int)s.triggerRight); }
        lb = s.button;
    }
    /* the A / B buttons are analog on the controller: pressed, they read near full scale (Dolphin reports 0xFF).  Games that
     * read the pressure (JSystem menus) saw 0 for a pressed A from the keyboard / remapped pads. */
    if ((s.button & PAD_BUTTON_A) && s.analogA < 0x80) s.analogA = 0xFF;
    if ((s.button & PAD_BUTTON_B) && s.analogB < 0x80) s.analogB = 0xFF;
    out[0] = (u8)(s.button >> 8); out[1] = (u8)s.button;
    out[2] = (u8)s.stickX; out[3] = (u8)s.stickY; out[4] = (u8)s.substickX; out[5] = (u8)s.substickY;
    out[6] = s.triggerLeft; out[7] = s.triggerRight; out[8] = s.analogA; out[9] = s.analogB; out[10] = (u8)s.err; out[11] = 0;
    gc2pc_launcher_pad(port, out);   /* T99z58: the launcher's Games list takes its buttons (launcher build only) */
}
extern "C" void platform_pad_clamp(u8 st[48]) {
    PADStatus t[4]; memset(t, 0, sizeof t);
    for (int p = 0; p < 4; p++) {
        const u8* b = st + p * 12;
        t[p].button = (u16)((b[0] << 8) | b[1]); t[p].stickX = (s8)b[2]; t[p].stickY = (s8)b[3];
        t[p].substickX = (s8)b[4]; t[p].substickY = (s8)b[5]; t[p].triggerLeft = b[6]; t[p].triggerRight = b[7];
        t[p].analogA = b[8]; t[p].analogB = b[9]; t[p].err = (s8)b[10];
    }
    PADClamp(t);
    for (int p = 0; p < 4; p++) {
        u8* b = st + p * 12;
        b[2] = (u8)t[p].stickX; b[3] = (u8)t[p].stickY; b[4] = (u8)t[p].substickX; b[5] = (u8)t[p].substickY;
        b[6] = t[p].triggerLeft; b[7] = t[p].triggerRight;
    }
}
/* T99z10 gc2pc_padcircle: PADClampCircle has its own clamp (a circle of radius 56 for the main stick, 44 for the C stick) and was
 * routed to PADClamp's octagon (up to 72 / 59): a game scaled for the circle got stick values past its range (Call of Duty: Finest
 * Hour calls PADClampCircle after every PADRead).  GC2PC_NO_PADCIRCLE=1: the octagon as before. */
extern "C" void platform_pad_clamp_circle(u8 st[48]) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PADCIRCLE") != NULL;
    if (off) { platform_pad_clamp(st); return; }
    PADStatus t[4]; memset(t, 0, sizeof t);
    for (int p = 0; p < 4; p++) {
        const u8* b = st + p * 12;
        t[p].button = (u16)((b[0] << 8) | b[1]); t[p].stickX = (s8)b[2]; t[p].stickY = (s8)b[3];
        t[p].substickX = (s8)b[4]; t[p].substickY = (s8)b[5]; t[p].triggerLeft = b[6]; t[p].triggerRight = b[7];
        t[p].analogA = b[8]; t[p].analogB = b[9]; t[p].err = (s8)b[10];
    }
    PADClampCircle(t);
    for (int p = 0; p < 4; p++) {
        u8* b = st + p * 12;
        b[2] = (u8)t[p].stickX; b[3] = (u8)t[p].stickY; b[4] = (u8)t[p].substickX; b[5] = (u8)t[p].substickY;
        b[6] = t[p].triggerLeft; b[7] = t[p].triggerRight;
    }
}
extern "C" void platform_pad_motor(u32 chan, u32 cmd) { if (chan < 4) g_motor_on[chan] = (cmd == 1 /* PAD_MOTOR_RUMBLE */); PADControlMotor(chan, g_cfg.rumble ? cmd : 0); }

/* The game copies the depth buffer into a texture (Mario Kart Double Dash's screen effects); with MSAA on the renderer
 * cannot, and that effect drew black over the picture.  Anti-aliasing is switched off in this game's settings file, so
 * the next start is correct (the CMakeLists patch "gc2pc_depthms" calls this once). */
extern "C" void gc2pc_msaa_depth_copy(void) {
    static bool done = false; if (done) return; done = true;
    if (g_cfg.msaa <= 1) return;
    g_cfg.msaa = 1; save_ini();
    fprintf(g_log ? g_log : stderr, "[ttyd] this game copies depth with MSAA on: anti-aliasing switched off in the settings - restart the game\n");
}

/* T99f: window messages while no frame is presented (runtime/hle/vi_dvd_pad.c hle_vi_poll, main thread only).  Messages were only
 * handled at a present, so a game that presents nothing for 5 s (SSX 3 between its boot videos while its main thread waits for the
 * GPU queue to drain; long loads) got "Not Responding" from Windows and its window could not be moved or focused.  This only lets
 * Windows deliver them into SDL's queue; the events themselves are read at the next present as before. */
extern "C" void platform_pump_os(void) { if (g_ready) SDL_PumpEvents(); }
