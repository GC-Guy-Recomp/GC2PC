/* T99z98 gc2pc_retroach: RetroAchievements (Casual mode) for the converted games.  See achievements.cpp. */
#ifndef GC2PC_ACHIEVEMENTS_H
#define GC2PC_ACHIEVEMENTS_H
#include <string>
#include <vector>

struct Gc2pcRaRow { std::string title, description, progress; unsigned points = 0; bool unlocked = false; };

void gc2pc_ra_start(const char* game_dir);   /* once, when the game starts (not in the GameCube Menu) */
void gc2pc_ra_frame();                       /* once per retrace, on the game's thread */
void gc2pc_ra_idle();                        /* while the game is paused (the window is minimised) */
void gc2pc_ra_draw();                        /* in the UI frame: pop-ups and indicators */
void gc2pc_ra_shutdown();                    /* the game closes */
std::string gc2pc_ra_status();               /* one line for the F1 menu */
std::vector<Gc2pcRaRow> gc2pc_ra_rows();     /* the game's achievements, for the F1 menu */
bool gc2pc_ra_popups();
void gc2pc_ra_set_popups(bool on);
bool gc2pc_ra_enabled();
void gc2pc_ra_set_enabled(bool on);          /* takes effect the next time a game starts */
#endif
