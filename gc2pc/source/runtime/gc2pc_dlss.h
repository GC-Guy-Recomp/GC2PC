#ifndef GC2PC_DLSS_H
#define GC2PC_DLSS_H
/* T99z49 gc2pc_dlss: DLSS 5 with neural rendering through ReShade 6.8 + DLSS5-Feeder + RenoDX DLSS5 (the files of the
 * "DLSS pack", put next to the exe by Installer.ps1).  Off by default.  When dlss=1 in the game's .ini, the exe loads
 * ReShade64.dll before the renderer starts and uses Direct3D 11.  F1 > DLSS Settings changes everything below.
 * Implementation: runtime/win_restart.cpp (Windows only).  GC2PC_NO_DLSS=1: ReShade is never loaded. */
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    int on;            /* dlss: 1 = load ReShade + DLSS at start (restart to change) */
    int neural;        /* dlss_neural: neural rendering (RenoDX NeuralUplift); switched live */
    int style;         /* dlss_style: RenoDX NRStyle 0 default, 1 natural, 2 cinematic (restart) */
    int preset;        /* dlss_preset: RenoDX NRPreset 0 default, 1..3 = preset #1..#3 (restart) */
    float intensity, global_tone, local_tone, structure, skin;   /* RenoDX NRIntensity, NRGlobalTone, NRLocalTone, NRLocalStructure, NRSkinStructure (restart) */
    int auto_mask, ui_correction;   /* RenoDX NRAutoMask, NRUICorrection (restart) */
    int work_res;      /* dlss_work_resolution: DLSS5-Feeder work_resolution in % (live) */
    int upscale;       /* dlss_upscale: Feeder work_upscale 0 bilinear, 1 FSR 1, 2 DLSS SR (live) */
    float sharpness;   /* dlss_sharpness: Feeder work_sharpness 0..1 (live) */
    int frame_gen;     /* T99z57 frame_gen: gc2pc's own frame generation (runtime/patches/framegen.inc; live, no restart). Not tied to DLSS */
} Gc2pcDlss;
static inline void gc2pc_dlss_defaults(Gc2pcDlss* d) {
    /* RenoDX v4.7's own defaults (read from its settings loader); auto mask on as the AiO swapper set it; Feeder values as AiO wrote them */
    d->on = 0; d->neural = 0; d->style = 0; d->preset = 0;
    d->intensity = 1.f; d->global_tone = 1.f; d->local_tone = 1.f; d->structure = 1.f; d->skin = -1.f;
    d->auto_mask = 1; d->ui_correction = 0;
    d->work_res = 100; d->upscale = 0; d->sharpness = 0.3f;
    d->frame_gen = 0;
}
/* state of this run: 0 = DLSS off in the settings, 1 = running, 2 = DLSS files missing in the game folder,
 * 3 = ReShade64.dll could not be loaded, 4 = GC2PC_NO_DLSS=1, 5 = the Feeder stopped after a GPU error (T99z56) */
int gc2pc_dlss_start(const Gc2pcDlss* d);   /* before the renderer starts; writes ReShade.ini / dlss5-feed.cfg; returns the state */
int gc2pc_dlss_state(void);
int gc2pc_dlss_nr_avail(void);              /* T99z90: while running: 1 = neural rendering possible, 2 = nvngx_dlssnr.dll missing, 3 = renodx-dlss5.addon64 missing; 0 = not running */
void gc2pc_dlss_poll(void);                 /* every frame: finds RenoDX once ReShade has loaded it and hooks its key reads */
int gc2pc_dlss_live_level(void);            /* T99z50: 2 = every RenoDX setting applies while playing, 1 = only neural on/off, 0 = restart */
void gc2pc_dlss_apply(const Gc2pcDlss* d);  /* T99z50: hand RenoDX the changed settings (live when live_level is 2) */
int gc2pc_dlss_nr_live(void);               /* 1 = neural rendering can be switched while the game runs */
int gc2pc_dlss_nr_on(void);                 /* neural rendering as RenoDX has it now (tracked) */
void gc2pc_dlss_nr_set(int on);             /* switch neural rendering (live) */
void gc2pc_dlss_feed_write(const Gc2pcDlss* d);   /* Feeder settings; the Feeder reads its file again every 60 frames */
#ifdef __cplusplus
}
#endif
#endif
