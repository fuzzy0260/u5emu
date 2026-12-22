/* u5track - what the player is playing: state, times, track number, file name and ID3 tags.
 *
 * Portable C99. Reads firmware memory (addresses of firmware 1.57 KR) and the data drive; changes nothing.
 * Made for a front end's window title, "next track" notice or a phone's media controls.
 */
#ifndef U5TRACK_H
#define U5TRACK_H
#include "u5mach.h"

enum { U5_PLAY_STOPPED = 0, U5_PLAY_PLAYING = 3, U5_PLAY_PAUSED = 4, U5_PLAY_SEEKING = 5 };   /* other values: treat as busy */
enum { U5_TEXT_TITLE = 1, U5_TEXT_ARTIST = 2, U5_TEXT_ALBUM = 4 };

typedef struct u5track {
    uint32_t state;                     /* U5_PLAY_* */
    uint32_t elapsed_ms, total_ms;      /* total is whole seconds, as the firmware knows it */
    uint32_t index, count;              /* 1-based position in the play list, its length */
    uint32_t rate, channels, kbps;
    uint32_t size, dirent_sector;       /* identify the file; both change with the track */
    uint32_t local_text;                /* U5_TEXT_* bits: that tag is in the tagger's local code page (Korean files: CP949),
                                           not UTF-8; the host converts it */
    char file[784];                     /* file name, UTF-8 */
    char title[512], artist[512], album[512];      /* empty when the file has no such tag */
} u5track;

/* Fill 't'. Pass the same structure every time (zeroed before the first call): the names are only read again when the
 * file has changed. Returns 1 if a track is loaded, 0 if not (numbers zeroed, names cleared). Call between u5m_run calls. */
U5API int u5m_track(u5m *m, u5track *t);

#endif
