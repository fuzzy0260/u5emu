/* u5session - a complete player for a front end: the machine, its drives, the music folder, power and saved state.
 *
 * Portable C99 on top of u5mach / u5folder / u5track. It does what tools/u5app.py does on the PC, for hosts without
 * Python (the Android app). Not thread-safe: call everything from the one thread that runs the emulator.
 *
 * Files:  firmware dir   sec2_play.bin, sys_50.bin, sys_60.bin, sys_70.bin, hidden_0B.bin, hidden_0C.bin (never changed)
 *         state file     everything the player keeps, in one file that is replaced as a whole
 *         music dir      the player's drive as a folder; deleted files go to <music>/.u5trash. Names starting with a dot
 *                        are not shown to the player.
 */
#ifndef U5SESSION_H
#define U5SESSION_H
#include "u5mach.h"
#include "u5track.h"

typedef struct u5s u5s;

typedef struct u5sconf {
    const char *firmware_dir, *state_file, *music_dir;       /* UTF-8 */
    int32_t seconds_east;                                    /* time zone, for file dates */
    int32_t start_volume;                                    /* 1..30: the volume after every switch-on; 0 = the firmware's own (the last one, 15 at most) */
    void *ud;
    void (*log)(void *ud, const char *msg);                  /* may be NULL */
    void (*audio)(void *ud, const int16_t *pcm, uint32_t frames, uint32_t rate);         /* interleaved stereo */
    void (*audio_in)(void *ud, int16_t *pcm, uint32_t frames, uint32_t rate);            /* may be NULL (silence) */
    int32_t resume;                                          /* 1 = go on exactly where the last session ended; 0 = start the player afresh, with its settings kept */
} u5sconf;

enum { U5S_ON, U5S_BOOTING, U5S_OFF, U5S_FAILED };
enum { U5S_UP = 3, U5S_DOWN = 4, U5S_LEFT = 2, U5S_RIGHT = 1, U5S_OK = 5, U5S_BACK = 6, U5S_POWER = 8, U5S_MORE = 10 };

/* Switch on: start the firmware, or continue where the state file ends (resume). NULL = out of memory or no firmware. */
U5API u5s *u5s_open(const u5sconf *c);
U5API void u5s_close(u5s *s);                                /* saves first */

U5API int  u5s_run(u5s *s, uint64_t ticks);                  /* returns the state; does nothing when off or failed */
U5API uint64_t u5s_time(const u5s *s);                       /* ticks run since u5s_open; never goes back */
U5API int  u5s_state(const u5s *s);
U5API const char *u5s_note(const u5s *s);                    /* short text about a problem, or "" */
U5API void u5s_button(u5s *s, int button, int down);         /* when off, power switches on */
U5API void u5s_power_cycle(u5s *s);                          /* off and on again, e.g. to find new music */
U5API void u5s_set_start_volume(u5s *s, int v);              /* changes start_volume; acts at the next switch-on */
U5API int  u5s_save(u5s *s);                                 /* 0 = ok; also call it now and then */
U5API int  u5s_music_changed(u5s *s);                        /* 1 = the folder has changes the player has not seen */

/* 128 x 64 pixels, one byte each (0..15), row by row. 'serial' changes with the picture. */
U5API const uint8_t *u5s_screen(u5s *s, uint32_t *serial);
U5API int  u5s_track(u5s *s, u5track *t);                    /* like u5m_track; 0 = nothing loaded or player off */
U5API int  u5s_recording(const u5s *s);                      /* the player used the microphone during the last second */

#endif
