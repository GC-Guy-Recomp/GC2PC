#ifndef TTYD_PLATFORM_AURORA_H
#define TTYD_PLATFORM_AURORA_H
#include <aurora/aurora.h>
#include "gc2pc_dlss.h"   /* T99z49 */
#ifdef __cplusplus
extern "C" {
#endif
/* AUTO = widescreen to the window's own shape; 4_3 = original 4:3 centred; STRETCH = 4:3 picture stretched over the window;
 * 16_9 / 21_9 / 48_9 = a fixed shape: the game is laid out for that aspect and the picture is centred in the window with
 * bars where the window is shaped differently (a 48:9 triple-monitor window can run a 16:9 or 21:9 game in its middle). */
typedef enum { TTYD_ASPECT_AUTO = 0, TTYD_ASPECT_4_3 = 1, TTYD_ASPECT_STRETCH = 2, TTYD_ASPECT_16_9 = 3, TTYD_ASPECT_21_9 = 4, TTYD_ASPECT_48_9 = 5 } TtydAspect;
typedef struct {
    int window_width, window_height, fullscreen, vsync, msaa, aniso;
    TtydAspect aspect; AuroraBackend backend;
    int fps; float speed, fast_speed;
    int pause_on_focus_lost, background_input;
    char texture_pack[260]; int texture_pack_on;
    int btn[4]; /* physical source (0 south,1 west,2 east,3 north) for game A,B,X,Y */
    int rumble; int trigger_feel; int trigger_rumble; int fullscreen_now; int show_fps; int ws_fix; int ws_scan; int ws_cull; int kb_latch_ms; char audio_device[128]; char audio_driver[32];
    int audio; float volume;   /* volume 0..1 */
    float render_scale;   /* 0 = native window resolution, N = N x 480p height */
    char game_dir[1024], image[1024];
    int kb[20];        /* keyboard: SDL scancode for each game input (order: see KB_* in platform_aurora.cpp) */
    int input_mode;    /* 0 = controller + keyboard, 1 = keyboard only */
    char pad_light[16];   /* T99z97: colour light of PlayStation controllers in this game: default (controllers.ini light_default), off, or RRGGBB */
    int pad_assign[4]; /* T62: controller for each port: -2 auto (connected controllers dealt out in order), -1 none, N = controller N (0-based) */
    char card_b[1024]; /* T62: memory card in slot B: a Dolphin card image (.raw/.gcp) or a folder of .gci saves; empty = no card */
    Gc2pcDlss dlss;    /* T99z49: DLSS 5 / neural rendering (F1 > DLSS Settings), see gc2pc_dlss.h */
} TtydConfig;
void ttyd_config_defaults(TtydConfig*);
int ttyd_config_load(TtydConfig*, const char* path);
int platform_init(const TtydConfig*, int argc, char** argv);
int platform_warm_shaders(const TtydConfig*, int argc, char** argv);   /* T99z67 gc2pc_warmshaders: --gc2pc-warm-shaders (run by the converter) */
#ifdef __cplusplus
}
#endif
#endif
